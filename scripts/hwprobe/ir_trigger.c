/* Raw-usbfs UVC extension-unit TRIGGER/SET tool for EP17LM NIR.
 *
 * Reaches controls the uvcvideo V4L2 path cannot (e.g. a zero-length trigger
 * whose GET_LEN is unimplemented). Requires uvcvideo UNBOUND. Unbinds, claims
 * iface0, issues UVC_SET_CUR on unit 3, then releases + rebinds uvcvideo.
 *
 * Usage:
 *   ir_trigger <sel>            -> SET_CUR size 0 (trigger) on unit 3
 *   ir_trigger <sel> <hex>..    -> SET_CUR with the given bytes
 *
 * Services (petrel-pipe-nir) must be stopped; the tool rebinds on exit.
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
#define USBDEVFS_CLAIM    0x8004550fu
#define USBDEVFS_RELEASE  0x80045510u
#define USBDEVFS_CONTROL  0xc0185500u
#define UNBIND "/sys/bus/usb/drivers/uvcvideo/unbind"
#define BIND   "/sys/bus/usb/drivers/uvcvideo/bind"
#define DEVNUM "/sys/bus/usb/devices/1-1.2/devnum"
#define UNIT   3

static void sw(const char *f, const char *v){
    int d=open(f,O_WRONLY);
    if(d<0){fprintf(stderr,"open %s: %s\n",f,strerror(errno));return;}
    if(write(d,v,strlen(v))<0)fprintf(stderr,"write %s: %s\n",f,strerror(errno));
    close(d);
}
static void rebind(void){ sw(BIND,"1-1.2:1.0\n"); sleep(1); sw(BIND,"1-1.2:1.1\n"); sleep(2); }
static int uvc_bound(void){
    int n=0;
    if(access("/sys/bus/usb/drivers/uvcvideo/1-1.2:1.0",F_OK)==0)n++;
    if(access("/sys/bus/usb/drivers/uvcvideo/1-1.2:1.1",F_OK)==0)n++;
    return n;
}
/* OUT or IN control. dir: 0=OUT(set),1=IN(get). Returns bytes or -errno. */
static int xfer(int fd,int dir,uint8_t req,uint16_t wv,uint16_t wi,uint8_t*buf,int len){
    struct usbdevfs_ctrltransfer t;
    memset(&t,0,sizeof t);
    t.bRequestType= (dir?0x81:0x21);
    t.bRequest=req; t.wValue=wv; t.wIndex=wi; t.wLength=len;
    t.timeout=3000; t.data=buf;
    errno=0;
    int r=ioctl(fd,USBDEVFS_CONTROL,&t);
    return r<0? -errno : r;
}
int main(int argc,char**argv){
    if(argc<2){ printf("usage: ir_trigger <sel> [hex..]\n"); return 2; }
    int sel=atoi(argv[1]);
    printf("uvc bound before: %d\n",uvc_bound());
    if(uvc_bound()>0){ sw(UNBIND,"1-1.2:1.0\n"); sleep(1); sw(UNBIND,"1-1.2:1.1\n"); sleep(2); }
    if(uvc_bound()>0){ printf("ABORT: still bound -> rebind\n"); rebind(); return 2; }
    printf("unbound OK\n");
    char tmp[16]="";
    { int f=open(DEVNUM,O_RDONLY); if(f>=0){ssize_t r=read(f,tmp,sizeof tmp-1); if(r>0)tmp[r]=0; close(f);} }
    char p1[256],p2[256];
    snprintf(p1,256,"/dev/bus/usb/001/%s",tmp);
    snprintf(p2,256,"/dev/bus/usb/001/%03d",atoi(tmp));
    int fd=-1;
    for(int t=0;t<40&&fd<0;t++){
        fd=open(p1,O_RDWR);
        if(fd<0){ fd=open(p2,O_RDWR); }
        if(fd<0)usleep(100000);
    }
    if(fd<0){ fprintf(stderr,"open node: %s\n",strerror(errno)); rebind(); return 1; }
    printf("opened usbfs node\n");
    int ifnum=0;
    if(ioctl(fd,USBDEVFS_CLAIM,&ifnum)){ fprintf(stderr,"claim0: %s\n",strerror(errno)); rebind(); return 1; }
    printf("claimed iface0\n");

    /* First: try GET_LEN/GET_INFO on the target sel to reconfirm (read-only). */
    uint8_t b2[2]={0,0};
    int rl=xfer(fd,1,0x85,(uint16_t)(sel<<8),(UNIT<<8)|0,b2,2);
    uint8_t bi[1]={0};
    int ri=xfer(fd,1,0x86,(uint16_t)(sel<<8),(UNIT<<8)|0,bi,1);
    printf("pre: GET_LEN sel%d rc=%d%s | GET_INFO rc=%d%s\n",
        sel, rl, rl<0?"(fail)":"", ri, ri<0?"(fail)":"");

    /* Build payload */
    int n = argc-2;
    uint8_t val[16]={0};
    for(int i=0;i<n&&i<16;i++) val[i]=(uint8_t)strtol(argv[2+i],NULL,16);
    printf("SET_CUR sel%d unit%d len=%d val=", sel, UNIT, n);
    for(int i=0;i<n;i++) printf("%02x ",val[i]);
    printf("\n");
    int r=xfer(fd,0,0x01,(uint16_t)(sel<<8),(UNIT<<8)|0,n?val:NULL,n);
    if(r<0) printf("SET_CUR rc=%d (%s)\n", r, strerror(-r));
    else    printf("SET_CUR rc=%d (ok, %d bytes out)\n", r, n);

    ifnum=0; ioctl(fd,USBDEVFS_RELEASE,&ifnum);
    close(fd);
    rebind();
    printf("rebound, uvc bound after: %d\n",uvc_bound());
    return r<0?1:0;
}
