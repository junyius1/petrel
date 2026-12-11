import os, struct, sys
fd = os.open(sys.argv[1], os.O_RDWR)
def ct(rtype, req, wval, widx, wlen, data=None):
    os.write(fd, struct.pack("<BBHHH", rtype, req, wval, widx, wlen))
    out = os.read(fd, wlen) if wlen else b""
    if data is not None:
        os.write(fd, data)
    return out
# UVC: bRequest = (UVC_CS_REQ<<4) | UVC_CS_xxx ; GET_CUR=0x00 -> req=0x14
# wValue = (CS_SEL << 8) | data_sel ; wIndex = unit id (<<8 per UVC spec for ext unit)
REQ_GET_CUR = 0x14
REQ_GET_LEN = 0x17
REQ_GET_DEF = 0x11
REQ_GET_MIN = 0x15
REQ_GET_MAX = 0x16
UNIT = 3
def probe(tag, req, widx_shift):
    print("== ext-unit 3: %s wIndex%s ==" % (tag, "high" if widx_shift else "low"))
    for sel in range(5):
        widx = (UNIT << 8) if widx_shift else UNIT
        try:
            v = ct(0x21, req, (sel << 8) | 0x00, widx, 1)
            print("  sel %d: 0x%02x" % (sel, v[0]))
        except OSError as e:
            print("  sel %d: FAIL %s" % (sel, e.strerror))
probe("GET_CUR", REQ_GET_CUR, False)
probe("GET_CUR", REQ_GET_CUR, True)
probe("GET_LEN", REQ_GET_LEN, False)
# Also try treating the IR light as a standard UVC "Power Line Frequency"?? No.
# Try camera-terminal + processing unit feature selectors via standard mapping is done by v4l2 already (none).
