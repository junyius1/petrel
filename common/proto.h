/*
 * Petrel NVR V1 — UDS 协议（单一事实源，C 侧）
 *
 * petrel-pipe（C 守护进程，每路一个）通过 Unix domain stream socket 暴露业务接口。
 * 消息帧格式：
 *
 *     +--------+----------+------------------+
 *     | type   | length   | payload (JSON)   |
 *     | 1 byte | 4 BE u32 | length bytes     |
 *     +--------+----------+------------------+
 *
 *   - type: 见 PRT_* 常量
 *   - length: payload 字节数（JSON, UTF-8）
 *   - payload: 紧凑 JSON（无多余空白）
 *
 * 请求/应答：ctrl / detector 发 request，pipe 回一个同 type 的 response，
 *   payload 含 "ok":true/false 与 "error"（失败时）。
 *
 * 注意：本头与 common/proto.py 必须同步修改；tests/test_proto_sync.py 保证两侧常量一致。
 */
#ifndef PETREL_PROTO_H
#define PETREL_PROTO_H

#include <stdint.h>

/* 消息类型 */
enum {
    PRT_SET_BOXES     = 1,  /* detector -> pipe：设置检测框（含 TTL）          */
    PRT_REQUEST_FRAME = 2,  /* detector -> pipe：拉取最新帧（RGA 降采样 NV12） */
    PRT_START_REC     = 3,  /* ctrl     -> pipe：开始录像                      */
    PRT_STOP_REC      = 4,  /* ctrl     -> pipe：停止录像（落 moov + 正式名）  */
    PRT_STATS         = 5,  /* any      -> pipe：采集/编码统计                 */
    PRT_PING          = 6,  /* any      -> pipe：存活探测                      */
};

#define PRT_SOCKET_DIR   "/run/petrel"          /* 运行期 socket 目录 */
#define PRT_SOCKET_NAME(cam) PRT_SOCKET_DIR "/pipe-" cam ".sock"
/* 例：PRT_SOCKET_NAME("rgb") -> /run/petrel/pipe-rgb.sock */

/* response payload 约定字段：
 *   ok        : bool
 *   error     : string（仅失败时）
 *   各 type 专属字段见 proto.py 文档 / ARCHITECTURE.md
 */

#endif /* PETREL_PROTO_H */
