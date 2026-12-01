import socket, struct, argparse

def recv_exact(s, n):
    b = b""
    while len(b) < n:
        c = s.recv(n - len(b))
        if not c: raise ConnectionError("соединение закрыто")
        b += c
    return b

def dsp_write(s, addr, data, safeload=0):
    s.sendall(struct.pack(">BBB", 0x09, safeload, 0)
              + struct.pack(">I", 14 + len(data)) + b"\x00"
              + struct.pack(">I", len(data))
              + struct.pack(">H", addr) + data)

def dsp_read(s, addr, n):
    s.sendall(struct.pack(">B", 0x0A) + struct.pack(">I", 12) + b"\x00"
              + struct.pack(">I", n) + struct.pack(">H", addr))
    h = recv_exact(s, 14)
    if h[0] != 0x0B: raise ValueError("неверный ответ: " + h.hex())
    ln = struct.unpack(">I", h[6:10])[0]
    return (recv_exact(s, ln) if ln else b""), h[12]

ap = argparse.ArgumentParser()
ap.add_argument("--ip", required=True)
ap.add_argument("--port", type=int, default=8086)
ap.add_argument("--addr", default="0x0000")
a = ap.parse_args()
addr = int(a.addr, 0)

s = socket.create_connection((a.ip, a.port), timeout=5)
s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
print(f"подключено к {a.ip}:{a.port}")

before, _ = dsp_read(s, addr, 4)
print(f"read  0x{addr:04X} до записи : {before.hex(' ')}")
pat = bytes.fromhex("deadbeef")
dsp_write(s, addr, pat)
after, _ = dsp_read(s, addr, 4)
print(f"write 0x{addr:04X}           : {pat.hex(' ')}")
print(f"read  0x{addr:04X} после     : {after.hex(' ')}")

if after == pat:
    print("OK: SPI-связь с DSP работает, мост исправен")
elif after in (b"\x00"*4, b"\xff"*4):
    print("НЕТ СВЯЗИ: нули/FF — проверь MCLK, RESET, SPI-режим платы, CS, землю")
else:
    print("ДАННЫЕ НЕ СОВПАЛИ: проверь режим SPI (3), снизь частоту до 4 МГц, провода")
s.close()