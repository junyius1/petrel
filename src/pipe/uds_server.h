/*
 * uds_server — petrel-pipe 的 Unix domain socket 服务（P1：stats/ping）
 *
 * 帧协议见 common/proto.h：[1B type][4B BE length][JSON payload]
 * P1 支持：PRT_STATS / PRT_PING。P3 扩展 set_boxes/request_frame/start_rec/stop_rec。
 *
 * 非阻塞集成到主循环：本模块提供 listen fd + 一次 poll 后的客户端处理。
 * 单客户端串行处理（检测器/ctrl 低频调用，足够）。
 */
#ifndef PETREL_UDS_SERVER_H
#define PETREL_UDS_SERVER_H

#include "v4l2_capture.h"
#include "cconfig.h"
#include "hwpipe.h"
#include "recorder.h"

typedef struct uds_server uds_server_t;

/* 创建监听 socket（先 unlink 旧 socket）。失败 NULL。 */
uds_server_t *uds_server_start(const char *sockpath);
void          uds_server_stop(uds_server_t *s);

/* 返回 listen fd（-1 若未启动） */
int uds_server_fd(const uds_server_t *s);

/*
 * 处理一次客户端请求（poll 已确认可读）。阻塞读完整一帧，回一帧。
 * P1: stats/ping。P3: set_boxes（写 hwpipe 框队列）、request_frame
 * （hwpipe 最近一帧 640x480 NV12 裸字节）、start_rec/stop_rec（frag MP4）。
 * 返回 0=正常处理/断开，-1=协议错误（已断开连接）。
 */
int uds_server_handle(uds_server_t *s, const v4l2_cap_t *cap, const char *cam,
                      long reconnect_interval_ms, const cconfig_t *cfg,
                      hwpipe_t *pipe, recorder_t *rec, int pipeline_dead);

#endif
