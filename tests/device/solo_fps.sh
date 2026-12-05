#!/bin/bash
BIN=/tmp/petrel-build
CAM=$1; DUR=${2:-40}
pkill -f petrel-pipe 2>/dev/null; sleep 1
"$BIN/petrel-pipe" --cam "$CAM" --config "$BIN/config.example.yaml" >/tmp/pipe-$CAM.log 2>&1 &
P=$!
sleep 2
q() {
python3 - "$1" <<'PY'
import json,socket,struct,sys
cam=sys.argv[1]
s=socket.socket(socket.AF_UNIX,socket.SOCK_STREAM)
s.connect("/run/petrel/pipe-%s.sock"%cam)
s.sendall(struct.pack(">BI",5,0)+b"{}")
h=s.recv(5); ln=struct.unpack(">I",h[1:])[0]; buf=b""
while len(buf)<ln: buf+=s.recv(ln-len(buf))
print(json.loads(buf.decode())["frames_captured"])
PY
}
s0=$(q "$CAM")
sleep "$DUR"
s1=$(q "$CAM")
kill $P 2>/dev/null
echo "$CAM solo: $((s1-s0)) frames in ${DUR}s"
