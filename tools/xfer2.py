#!/usr/bin/env python3
import socket, sys, os, time

HOST = os.environ.get("CMI_HOST", "192.168.7.2")
PORT = 2222

def xfer(cmd, payload=b""):
    s = socket.create_connection((HOST, PORT), timeout=60)
    s.sendall((cmd + "\n").encode())
    if payload:
        s.sendall(payload)
    s.shutdown(socket.SHUT_WR)
    out = b""
    while True:
        c = s.recv(65536)
        if not c:
            break
        out += c
    s.close()
    return out

def main():
    if len(sys.argv) < 2:
        print("usage: xfer2.py ping|ls|get|put|exec|spawn|rm|mkdir|chmod|sysctl|rename ...")
        return 1
    op = sys.argv[1]
    if op == "ping":
        print(xfer("PING").decode("utf-8", "replace"))
    elif op == "ls":
        print(xfer("LIST " + sys.argv[2]).decode("utf-8", "replace"))
    elif op == "get":
        out = xfer("GET " + sys.argv[2])
        if out.startswith(b"OK"):
            nl = out.find(b"\n"); size = int(out[4:nl]); data = out[nl+1:]
            open(sys.argv[3], "wb").write(data)
            print(f"got {len(data)} bytes (declared {size})")
        else:
            print("ERR", out[:200]); return 1
    elif op == "put":
        data = open(sys.argv[2], "rb").read()
        print(xfer(f"PUT {sys.argv[3]} {len(data)}", data).decode("utf-8", "replace").strip())
    elif op == "exec":
        print(xfer("EXEC " + " ".join(sys.argv[2:])).decode("utf-8", "replace"))
    elif op == "spawn":
        print(xfer("SPAWN " + " ".join(sys.argv[2:])).decode("utf-8", "replace"))
    elif op == "rm":
        print(xfer("RM " + sys.argv[2]).decode("utf-8", "replace").strip())
    elif op == "mkdir":
        print(xfer("MKDIR " + sys.argv[2]).decode("utf-8", "replace").strip())
    elif op == "chmod":
        print(xfer("CHMOD " + sys.argv[2] + " " + sys.argv[3]).decode("utf-8", "replace").strip())
    elif op == "sysctl":
        print(xfer("SYSCTL " + " ".join(sys.argv[2:])).decode("utf-8", "replace"))
    elif op == "rename":
        print(xfer("RENAME " + sys.argv[2] + " " + sys.argv[3]).decode("utf-8", "replace").strip())
    else:
        print("unknown", op); return 1
    return 0

if __name__ == "__main__":
    sys.exit(main())
