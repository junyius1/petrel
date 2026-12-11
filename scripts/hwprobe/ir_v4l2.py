import fcntl, os, struct, sys
dev = sys.argv[1]
fd = os.open(dev, os.O_RDWR)
# kernel 4.4 V4L2 ioctls (verified sizes): QUERYCTRL=_IOWR('V',0,v4l2_queryctrl[64])
QCTRL = 0xC0405600
QC = struct.Struct("<IBB2x32s4i2I")    # id,type,flags,res[2],name[32],min,max,step,default,res[2] = 64
assert QC.size == 64, QC.size
GCTRL = 0xC0085602
SCTRL = 0xC0085603
CTRL = struct.Struct("<II")
def q(cid):
    buf = QC.pack(cid, 0, 0, b"", 0, 0, 0, 0, 0, 0)
    try:
        v = QC.unpack(fcntl.ioctl(fd, QCTRL, buf))
        return v
    except OSError:
        return None
def g(cid):
    try:
        return CTRL.unpack(fcntl.ioctl(fd, GCTRL, CTRL.pack(cid, 0)))[1]
    except OSError:
        return None
def s(cid, val):
    fcntl.ioctl(fd, SCTRL, CTRL.pack(cid, val))
# The extension unit is unit id 3. uvcvideo maps vendor ctrl -> 0x08000000 | (unit<<16) | sel
print("== targeted scan: unit3 vendor selectors (0x08030000..0x08030007) ==")
found = []
for sel in range(8):
    cid = 0x08000000 | (3 << 16) | sel
    v = q(cid)
    if v and v[0] == cid:
        val = g(cid)
        nm = v[3].split(b"\0")[0].decode("ascii", "replace")
        print("  FOUND 0x%08x type=%d name='%s' [%d..%d] def=%d val=%s"
              % (v[0], v[1], nm, v[4], v[5], v[7], val))
        found.append(cid)
# broad scan across the private space in case unit id encoding differs
print("== broad scan 0x08000000..0x08001000 (stride 1) ==")
cnt = 0
for cid in range(0x08000000, 0x08001000):
    v = q(cid)
    if v and v[0] == cid:
        val = g(cid)
        nm = v[3].split(b"\0")[0].decode("ascii", "replace")
        print("  FOUND 0x%08x type=%d name='%s' [%d..%d] def=%d val=%s"
              % (v[0], v[1], nm, v[4], v[5], v[7], val))
        found.append(cid)
        cnt += 1
        if cnt > 40:
            break
if not found:
    print("  (no private controls exposed by uvcvideo)")
else:
    print("FOUND_COUNT=%d -> %s" % (len(found), found))
