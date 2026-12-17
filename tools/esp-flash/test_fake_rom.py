#!/usr/bin/env python3
"""Protocol test: runs esp-flash against a fake ESP32-C6 ROM bootloader on a pseudo-terminal.

This checks the SLIP framing, command layout, checksums, block sequencing, MD5 verify and
the --expect quick test. It does NOT prove behaviour on real silicon.
"""
import hashlib, os, pty, struct, subprocess, sys, tty, threading, time

HERE = os.path.dirname(os.path.abspath(__file__))
BIN = os.path.join(HERE, "esp-flash")

def slip_enc(b):
    return b"\xc0" + b.replace(b"\xdb", b"\xdb\xdd").replace(b"\xc0", b"\xdb\xdc") + b"\xc0"

class FakeRom(threading.Thread):
    def __init__(self, master, sync_after=0):
        super().__init__(daemon=True)
        self.m = master; self.flash = {}; self.log = []; self.begin = None
        self.finished = False; self.errors = []; self.corrupt_md5 = False
        self.skip_syncs = sync_after; self.baud_changed = None
    def reply(self, op, val=0, data=b"\x00\x00\x00\x00"):
        os.write(self.m, slip_enc(struct.pack("<BBHI", 1, op, len(data), val) + data))
    def run(self):
        buf = b""; frames = []
        while True:
            try: chunk = os.read(self.m, 4096)
            except OSError: return
            if not chunk: return
            buf += chunk
            while True:
                s = buf.find(b"\xc0")
                if s < 0: break
                e = buf.find(b"\xc0", s + 1)
                if e < 0: break
                raw = buf[s + 1:e]; buf = buf[e + 1:]
                if not raw: continue
                raw = raw.replace(b"\xdb\xdc", b"\xc0").replace(b"\xdb\xdd", b"\xdb")
                self.handle(raw)
    def handle(self, p):
        d, op, ln, chk = struct.unpack("<BBHI", p[:8]); data = p[8:]
        if d != 0 or ln != len(data): self.errors.append(f"bad header op={op:#x}"); return
        self.log.append(op)
        if op == 0x08:                      # SYNC
            if self.skip_syncs > 0: self.skip_syncs -= 1; return
            assert data == b"\x07\x07\x12\x20" + b"\x55" * 32
            for _ in range(8): self.reply(op, val=0x07071200)
        elif op in (0x0D, 0x0B):            # SPI_ATTACH / SET_PARAMS
            self.reply(op)
        elif op == 0x0F:                    # CHANGE_BAUD
            self.baud_changed = struct.unpack("<II", data); self.reply(op)
        elif op == 0x02:                    # FLASH_BEGIN
            size, blocks, bs, off, enc = struct.unpack("<IIIII", data)
            self.begin = (size, blocks, bs, off); self.next = 0; self.reply(op)
        elif op == 0x03:                    # FLASH_DATA
            n, seq, z1, z2 = struct.unpack("<IIII", data[:16]); blk = data[16:]
            x = 0xEF
            for b in blk: x ^= b
            if x != chk: self.errors.append(f"bad checksum seq {seq}"); self.reply(op, data=b"\x01\x07\x00\x00"); return
            if n != len(blk) or seq != self.next: self.errors.append(f"bad seq/len {seq} {n}"); self.reply(op, data=b"\x01\x05\x00\x00"); return
            self.flash[seq] = blk; self.next += 1; self.reply(op)
        elif op == 0x13:                    # MD5
            addr, size, _, _ = struct.unpack("<IIII", data)
            img = b"".join(self.flash[i] for i in sorted(self.flash))[:size]
            h = hashlib.md5(img).hexdigest().encode()
            if self.corrupt_md5: h = b"0" * 32
            self.reply(op, data=h + b"\x00\x00\x00\x00")
        else:
            self.errors.append(f"unexpected op {op:#x}"); self.reply(op, data=b"\x01\x05\x00\x00")

def run_case(name, image, extra, expect_rc=0, corrupt=False, sync_after=0, hello=True):
    master, slave = pty.openpty(); tty.setraw(slave); tty.setraw(master)
    dev = os.ttyname(slave)
    rom = FakeRom(master, sync_after); rom.corrupt_md5 = corrupt; rom.start()
    def app_banner():                 # after the flasher issues the final reset it reads the app
        time.sleep(1.0)
        if hello: os.write(master, b"\r\nhello hamza\r\n")
    threading.Thread(target=app_banner, daemon=True).start()
    p = subprocess.run([BIN, "-p", dev, "--no-reset"] + extra + [image], capture_output=True, text=True, timeout=120)
    ok = p.returncode == expect_rc and not rom.errors
    print(f"[{'PASS' if ok else 'FAIL'}] {name}: rc={p.returncode} (want {expect_rc}) fake-rom-errors={rom.errors}")
    if not ok: print(p.stdout[-800:], p.stderr[-800:])
    return ok, rom

def main():
    d = os.path.join(HERE, ".testtmp"); os.makedirs(d, exist_ok=True)
    # image with bytes that need SLIP escaping (0xC0, 0xDB), trailing 0xFF padding
    body = bytes([0xE9]) + bytes((i * 7) % 256 for i in range(1, 3000)) + b"\xc0\xdb\xc0\xdc\xdb" * 50
    img = body + b"\xff" * 20000
    a = os.path.join(d, "a.bin"); open(a, "wb").write(img)
    results = []
    ok, rom = run_case("flash+verify+expect", a, ["--expect", "hello hamza", "--expect-timeout", "5"])
    sent = b"".join(rom.flash[i] for i in sorted(rom.flash))
    trimmed = (len(body) + 0xFFF) & ~0xFFF
    same = sent.rstrip(b"\xff") == body.rstrip(b"\xff") and len(sent) >= len(body)
    print(f"[{'PASS' if same else 'FAIL'}] flash content equals image; blocks sent={len(rom.flash)} (trimmed from {-(-len(img)//1024)})")
    results += [ok, same, rom.begin[3] == 0]
    ok, _ = run_case("baud change 460800", a, ["-b", "460800"]); results.append(ok)
    ok, _ = run_case("MD5 mismatch is detected", a, [], expect_rc=1, corrupt=True); results.append(ok)
    ok, _ = run_case("expect fails when app silent", a, ["--expect", "hello hamza", "--expect-timeout", "2"],
                     expect_rc=3, hello=False); results.append(ok)
    ok, rom = run_case("non-0xE9 image rejected", os.path.join(d, "bad.bin"), [], expect_rc=1)
    results.append(ok)
    print("ALL PASS" if all(results) else "SOME FAILED"); return 0 if all(results) else 1

if __name__ == "__main__":
    d = os.path.join(HERE, ".testtmp"); os.makedirs(d, exist_ok=True)
    open(os.path.join(d, "bad.bin"), "wb").write(b"\x00" * 4096)
    sys.exit(main())
