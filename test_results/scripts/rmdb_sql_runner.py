import socket
import sys
import time

host = "127.0.0.1"
port = 8765
cmd_file = sys.argv[1]

with open(cmd_file, "r", encoding="utf-8") as f:
    cmds = [line.rstrip("\n") for line in f if line.strip()]

for _ in range(30):
    try:
        s = socket.socket()
        s.connect((host, port))
        break
    except OSError:
        time.sleep(0.2)
else:
    raise SystemExit("connect failed")

for cmd in cmds:
    s.sendall(cmd.encode("utf-8") + b"\x00")
    try:
        s.recv(16384)
    except OSError:
        break

s.close()
