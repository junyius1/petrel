/* Vendor device-recipient IN probe for EP17LM NIR (NO unbind, NO claim).
 * 4.4 devio.c check_ctrlrecip: USB_TYPE_VENDOR -> return 0 (no check).
 * Read-only: only IN transfers. Safe while uvcvideo is bound/streaming.
 */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <sys/ioctl.h>

struct usbdevfs_ctrltransfer {
    uint8_t  bRequestType;
    uint8_t  bRequest;
    uint16_t wValue;
    uint16_t wIndex;
    uint16_t wLength;
    uint32_t timeout;
    void    *data;
};
#define USBDEVFS_CONTROL _IOWR('U', 0, struct usbdevfs_ctrltransfer)

static int devnum(void){
    char tmp[16];
    int f=open("/sys/bus/usb/devices/1-1.2/devnum",O_RDONLY);
    if(f<0) return 0;
    ssize_t n=read(f,tmp,sizeof tmp-1);
    close(f);
    if(n>0){ tmp[n]=0; return atoi(tmp); }
    return 0;
}

static int do_get(int fd, uint8_t rt, uint8_t req, uint16_t wv, uint16_t wi,
                  uint16_t wlen, uint8_t *out){
    struct usbdevfs_ctrltransfer t;
    memset(&t, 0, sizeof t);
    t.bRequestType = rt; t.bRequest = req;
    t.wValue = wv; t.wIndex = wi; t.wLength = wlen;
    t.timeout = 1500; t.data = out;
    errno = 0;
    int r = ioctl(fd, USBDEVFS_CONTROL, &t);
    if (r < 0) return -errno;
    return r; /* bytes in */
}

int main(void){
    char devpath[256];
    snprintf(devpath, sizeof devpath, "/dev/bus/usb/001/%03d", devnum());
    int fd = open(devpath, O_RDWR);
    if (fd < 0){ fprintf(stderr, "open %s: %s\n", devpath, strerror(errno)); return 1; }
    printf("probing %s (vendor device-recipient IN, no unbind/claim)\n", devpath);
    uint8_t buf[64];
    int found = 0;
    for (int req = 0; req <= 0x14; req++){
        int r = do_get(fd, 0xC1, (uint8_t)req, 0, 0, 1, buf);
        if (r > 0){
            printf("VENDOR-IN req=0x%02x: r=%d val=0x%02x\n", req, r, buf[0]);
            found = 1;
        } else {
            printf("VENDOR-IN req=0x%02x: rc=%d (%s)\n", req, r, r<0?strerror(-r):"empty");
        }
    }
    if (!found)
      for (int req = 0; req <= 0x08; req++){
          int r = do_get(fd, 0xC1, (uint8_t)req, 0, 0, 4, buf);
          if (r > 0){ printf("VENDOR-IN4 req=0x%02x: r=%d %02x %02x %02x %02x\n",
                              req, r, buf[0],buf[1],buf[2],buf[3]); found = 1; }
      }
    for (int wi = 1; wi <= 2; wi++){
        int r = do_get(fd, 0xC1, 0x01, 0, (uint16_t)wi, 1, buf);
        if (r > 0) printf("VENDOR-IN req=0x01 wI=%d: r=%d val=0x%02x\n", wi, r, buf[0]);
    }
    close(fd);
    if (!found) printf("NO vendor device-recipient response found\n");
    return 0;
}
