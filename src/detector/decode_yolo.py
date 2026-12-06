# -*- coding: utf-8 -*-
"""YOLOv5 (v7.0) raw 检测张量 -> person 框。纯 numpy（设备 py3.6/numpy1.13 兼容）。

NPU 输出 = 3 个 raw conv 张量 (1, 255, gy, gx)，255 = na(3) * (4 box + 1 obj + 80 cls)。
解码复刻 YOLOv5 v7.0 Detect.forward：
  x = raw.view(1, na, 85, gy, gx).permute(0,1,3,4,2)
  xy, wh, conf = sigmoid(x).split(2, 2, nc+1, dim=4)
  xy = (xy * 2 + grid) * stride
  wh = (wh * 2) ** 2 * anchor_grid
v7.0 NMS: xc = pred[...,4] > conf_thres（obj 门控）；conf = obj * cls；person=cls0。
输出框为输入分辨率 (W,H) 的绝对像素坐标（xywh center 形式）。
"""
import numpy as np

# YOLOv5n COCO anchors（按 stride 8/16/32 排序，与 yolov5n.pt 一致）
ANCHORS = np.array([
    [[1.25, 1.625], [2.0, 3.75], [4.125, 2.875]],
    [[1.875, 3.8125], [3.875, 2.8125], [3.6875, 7.4375]],
    [[3.625, 2.8125], [4.875, 6.1875], [11.65625, 10.1875]],
], dtype=np.float32)
STRIDES = np.array([8, 16, 32], dtype=np.float32)
NA = 3
NC = 80
PERSON_IDX = 0


def _sigmoid(x):
    return 1.0 / (1.0 + np.exp(-x))


def _decode_scale(raw, stride_idx, img_w, img_h, obj_floor):
    """raw: (1, 255, gy, gx) -> (n, 85) 解码后（仅 obj>obj_floor 的候选），score 写入 [5].
    obj_floor 对齐 v7.0 的 `xc = obj > conf_thres` 门控。"""
    na, no = NA, NA * (4 + 1 + NC)
    _, c, gy, gx = raw.shape
    x = raw.reshape(1, na, no // na, gy, gx).transpose(0, 1, 3, 4, 2)  # 1,na,gy,gx,85
    s = _sigmoid(x)
    xy, wh, conf = s[..., :2], s[..., 2:4], s[..., 4:]
    gy_i, gx_i = np.mgrid[0:gy, 0:gx]
    grid = np.stack([gx_i, gy_i], axis=-1).astype(np.float32) - 0.5   # gx,gy,2
    stride = STRIDES[stride_idx]
    anchor_grid = np.stack([ANCHORS[stride_idx][:, 0], ANCHORS[stride_idx][:, 1]],
                           axis=-1).astype(np.float32).reshape(1, na, 1, 1, 2) * stride
    xy = (xy * 2 + grid) * stride                    # 1,na,gy,gx,2
    wh = (wh * 2) ** 2 * anchor_grid                 # (1,na,1,1,2)
    out = np.concatenate([xy, wh, conf], axis=-1).reshape(-1, 85)
    obj = out[:, 4]
    out = out[obj > obj_floor]
    if out.shape[0] == 0:
        return out
    score = out[:, 4] * out[:, 5 + PERSON_IDX]       # person conf = obj * cls[person]
    out = out[score > 0.0]
    if out.shape[0] == 0:
        return out
    out[:, 5 + PERSON_IDX] = score                    # 存最终 conf 到 [5]
    return out


def _nms_xywh(boxes, iou_thres, max_det=30, score_col=4):
    """boxes: (n,>=5) [cx,cy,w,h,<...>,score@score_col]。纯 numpy NMS（按 score_col 降序）。"""
    if boxes.shape[0] <= 1:
        return boxes
    order = boxes[:, score_col].argsort()[::-1]
    keep = []
    cx, cy, w, h = boxes[:, 0], boxes[:, 1], boxes[:, 2], boxes[:, 3]
    area = w * h
    suppress = np.zeros(boxes.shape[0], dtype=bool)
    for i in order:
        if suppress[i]:
            continue
        keep.append(int(i))
        if len(keep) >= max_det:
            break
        x1 = np.maximum(cx[i] - w[i] / 2, cx - w / 2)
        y1 = np.maximum(cy[i] - h[i] / 2, cy - h / 2)
        x2 = np.minimum(cx[i] + w[i] / 2, cx + w / 2)
        y2 = np.minimum(cy[i] + h[i] / 2, cy + h / 2)
        iw = np.clip(x2 - x1, 0, None)
        ih = np.clip(y2 - y1, 0, None)
        inter = iw * ih
        union = area[i] + area - inter
        iou = np.where(union > 0, inter / union, 0.0)
        suppress[np.where((iou > iou_thres) & (np.arange(len(suppress)) != i))[0]] = True
    if not keep:
        return boxes[:0]
    kept = boxes[keep]
    return kept[kept[:, score_col].argsort()[::-1]]


def _match_stride(raws, img_w, img_h):
    """按空间尺寸把 3 个 raw 张量匹配到 stride 8/16/32（对输出顺序鲁棒）。"""
    order = []
    for i, raw in enumerate(raws):
        _, _, gy, gx = raw.shape
        best, bd = 0, None
        for s_i in range(3):
            d = abs(gx - img_w / STRIDES[s_i]) + abs(gy - img_h / STRIDES[s_i])
            if bd is None or d < bd:
                bd, best = d, s_i
        order.append((best, i))
    return [idx for _, idx in sorted(order)]


def decode_person(raws, img_w, img_h, conf_thres=0.5, iou_thres=0.45, max_det=30):
    """raws: 3 个 raw 张量 (1,255,gy,gx)（RKNN 输出，任意顺序）。
    返回 [(x, y, w, h, score)] 输入分辨率绝对像素坐标（xyxy），person 框，按 conf 降序。"""
    idxs = _match_stride(raws, img_w, img_h)
    allb = []
    for s_i, r_i in enumerate(idxs):
        b = _decode_scale(np.asarray(raws[r_i], dtype=np.float32), s_i, img_w, img_h,
                          obj_floor=conf_thres)
        if b is not None and b.shape[0]:
            allb.append(b)
    if not allb:
        return []
    boxes = np.concatenate(allb, axis=0)
    boxes = boxes[boxes[:, 5 + PERSON_IDX] > conf_thres]
    if boxes.shape[0] == 0:
        return []
    boxes = _nms_xywh(boxes, iou_thres, max_det, score_col=5 + PERSON_IDX)
    res = []
    for r in boxes:
        x, y, w, h, sc = r[0], r[1], r[2], r[3], r[5 + PERSON_IDX]
        res.append((x - w / 2, y - h / 2, w, h, float(sc)))
    res.sort(key=lambda t: -t[4])
    return res


def boxes_to_video(boxes, src_w, src_h, dst_w, dst_h):
    """(x,y,w,h) 在 (src_w,src_h) 的像素框 -> (dst_w,dst_h) 像素框（线性映射）。"""
    out = []
    sx, sy = dst_w / float(src_w), dst_h / float(src_h)
    for b in boxes:
        x, y, w, h, sc = b[:5]
        out.append((x * sx, y * sy, w * sx, h * sy, sc))
    return out
