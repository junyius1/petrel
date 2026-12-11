/* EP17LM NIR extension-unit (XU) control tool via V4L2 UVCIOC_CTRL_QUERY.
 *
 * The uvcvideo driver performs the USB control transfers for us, so this
 * works WITHOUT unbinding uvcvideo, WITHOUT raw usbfs, and while the camera
 * is bound/streaming.  This is the same path v4l2-ctl user-controls use.
 *
 * Usage:
 *   ir_ctrl info              -> for sel 1..5: GET_LEN, GET_INFO, GET_CUR (full)
 *   ir_ctrl get <sel>         -> GET_CUR full bytes
 *   ir_ctrl set <sel> <hex>.. -> UVC_SET_CUR with the given bytes
 *   ir_ctrl zero <sel>        -> UVC_SET_CUR with all-zero bytes
 *
 * XU unit id = 3, bmControls = 0x1f -> selectors 1..5 (kernel: selector=bit+1).
 */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <sys/ioctl.h>
#include <linux/uvcvideo.h>   /* struct uvc_xu_control_query + UVCIOC_CTRL_QUERY (compiler-computed) */

#define XU_UNIT 3
static const char *DEV =
    "/dev/v4l/by-id/usb-C-ASPIRE_EP17LM_NIR_ASPIREIR2105280141-video-index0";

static int xu(int fd, uint8_t sel, uint8_t query, uint16_t size, uint8_t *buf){
    struct uvc_xu_control_query q;
    memset(&q, 0, sizeof q);
    q.unit = XU_UNIT;
    q.selector = sel;
    q.query = query;
    q.size = size;
    q.data = buf;
    errno = 0;
    int r = ioctl(fd, UVCIOC_CTRL_QUERY, &q);
    if (r < 0) return -errno;
    return r;
}

static void dump(const uint8_t *b, int n){
    for (int i = 0; i < n; i++) printf("%02x ", b[i]);
}

int main(int argc, char **argv){
    if (argc < 2){ printf("usage: ir_ctrl info|get|set|zero ...\n"); return 2; }
    int fd = open(DEV, O_RDWR);
    if (fd < 0){ fprintf(stderr, "open %s: %s\n", DEV, strerror(errno)); return 1; }
    int rc = 0;
    uint8_t buf[16];

    if (strcmp(argv[1], "info") == 0){
        for (int sel = 1; sel <= 5; sel++){
            uint8_t lenb[2] = {0,0};
            int r = xu(fd, sel, 0x85, 2, lenb);   /* GET_LEN */
            if (r < 0){ printf("sel%d: GET_LEN rc=%d (%s)\n", sel, r, strerror(-r)); continue; }
            uint16_t len = lenb[0] | (lenb[1] << 8);
            uint8_t inf = 0;
            r = xu(fd, sel, 0x86, 1, &inf);       /* GET_INFO */
            if (r < 0){ printf("sel%d: len=%u GET_INFO rc=%d\n", sel, len, r); continue; }
            printf("sel%d: len=%u info=0x%02x (GET=%d SET=%d AUTO=%d)\n",
                   sel, len, inf, inf & 1, inf & 2, inf & 8);
            if (len > 0 && len <= 16){
                uint8_t cur[16];
                r = xu(fd, sel, 0x81, len, cur);  /* GET_CUR */
                if (r < 0) printf("  GET_CUR rc=%d (%s)\n", r, strerror(-r));
                else { printf("  cur="); dump(cur, len); printf("\n"); }
            }
        }
    } else if (strcmp(argv[1], "get") == 0 && argc >= 3){
        int sel = atoi(argv[2]);
        uint8_t lenb[2] = {0,0};
        if (xu(fd, sel, 0x85, 2, lenb) < 0){ fprintf(stderr, "GET_LEN fail\n"); return 1; }
        uint16_t len = lenb[0] | (lenb[1] << 8);
        if (len == 0 || len > 16){ fprintf(stderr, "bad len %u\n", len); return 1; }
        if (xu(fd, sel, 0x81, len, buf) < 0){ fprintf(stderr, "GET_CUR fail\n"); return 1; }
        dump(buf, len); printf("\n");
    } else if ((strcmp(argv[1], "set") == 0 || strcmp(argv[1], "zero") == 0) && argc >= 3){
        int sel = atoi(argv[2]);
        uint8_t lenb[2] = {0,0};
        if (xu(fd, sel, 0x85, 2, lenb) < 0){ fprintf(stderr, "GET_LEN fail\n"); return 1; }
        uint16_t len = lenb[0] | (lenb[1] << 8);
        if (len == 0 || len > 16){ fprintf(stderr, "bad len %u\n", len); return 1; }
        uint8_t val[16];
        if (strcmp(argv[1], "zero") == 0){
            memset(val, 0, len);
        } else {
            if (argc - 3 < (int)len){ fprintf(stderr, "need %d hex bytes\n", len); return 1; }
            for (int i = 0; i < (int)len; i++) val[i] = (uint8_t)strtol(argv[3+i], NULL, 16);
        }
        printf("set sel%d len=%u val=", sel, len); dump(val, len); printf("\n");
        int r = xu(fd, sel, 0x01, len, val);      /* UVC_SET_CUR */
        if (r < 0){ fprintf(stderr, "SET_CUR rc=%d (%s)\n", r, strerror(-r)); rc = 1; }
        else printf("SET_CUR ok\n");
    } else {
        printf("usage: ir_ctrl info|get <sel>|set <sel> <hex>..|zero <sel>\n");
        rc = 2;
    }
    close(fd);
    return rc;
}
