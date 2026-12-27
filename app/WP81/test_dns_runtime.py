"""Test the packaged resolver with mock Windows and HTTPS answers.
Usage: python app/WP81/test_dns_runtime.py path/to/ARM.appx path/to/Megler.map
Requires pefile and Unicorn.
"""
import struct
from arm_host import cpu, symbols, words, hook, stop, stack
from unicorn.arm_const import UC_ARM_REG_R0, UC_ARM_REG_SP, UC_ARM_REG_LR, UC_ARM_REG_PC

# Give the ARM stack probe the thread environment block and stack limit.
cpu.cpr_write(15, 0, 13, 0, 2, 0, False, stop+0x5000)
words(stop+0x5008, stop+0x6000)

host, out, result = stop+0x1000, stop+0x2000, stop+0x3000
cpu.mem_write(host, b"example.org\0")
v4 = bytes([192, 0, 2, 1])
v6 = bytes.fromhex("20010db8000000000000000000000001")
configured = 1
enabled = True

def lookup(name, ipv4, ipv6, buf):
    assert name == host
    calls.append((ipv4, ipv6))
    if status == 1:
        cpu.mem_write(buf, v4)
        cpu.mem_write(buf+64, v6)
        words(buf+320, ipv4, ipv6)
    return status

def interfaces(ptr, limit, *_):
    # mg_netif has the count at offset 28 and the first sockaddr at 32.
    assert limit == 8
    words(ptr, 1, 2, 1)
    words(ptr+28, 1, configured)
    return 1

def windows(*_):
    calls.append("Windows")
    return 11001  # WSAHOST_NOT_FOUND

hook(symbols['wsa_start'], lambda *_: 1)
hook(symbols['mg_wp81_doh_enabled'], lambda *_: int(enabled))
hook(symbols['mg_wp81_dns_lookup'], lookup)
hook(symbols['mg_net_interfaces'], interfaces)
hook(symbols['mg_alloc'], lambda *_: result)
hook(symbols['wide_of'], lambda *_: host)
hook(symbols['free'], lambda *_: 0)
words(symbols['__imp_GetAddrInfoW'], hook(stop+0x4000, windows))

def resolve(answer, family=0, flags=0):
    global calls, status
    calls, status = [], answer
    cpu.reg_write(UC_ARM_REG_SP, stack)
    cpu.reg_write(UC_ARM_REG_LR, stop | 1)
    words(stack, out+4, 0)
    for i, arg in enumerate((host, family, flags, out)):
        cpu.reg_write(UC_ARM_REG_R0+i, arg)
    cpu.emu_start(symbols['mg_net_resolve'] | 1, stop, count=10000)
    assert cpu.reg_read(UC_ARM_REG_PC) == stop and cpu.reg_read(UC_ARM_REG_SP) == stack
    return cpu.reg_read(UC_ARM_REG_R0), calls, struct.unpack('<II', cpu.mem_read(out,8))

assert resolve(1) == (0, [(1,1)], (result,2))
assert cpu.mem_read(result+6,4) == v4 and cpu.mem_read(result+38,16) == v6
assert resolve(1,1) == (0, [(1,0)], (result,1))
assert resolve(1,2) == (0, [(0,1)], (result,1))
for code, expected in [(2,1), (3,4), (4,2)]:  # missing, no data, provider failure
    assert resolve(code) == (expected, [(1,1)], (0,0))
assert resolve(0) == (1, [(1,1), "Windows"], (0,0))
enabled = False
assert resolve(1) == (1, ["Windows"], (0,0))
enabled = True
assert resolve(1,flags=2) == (0, [(1,0)], (result,1))
configured = 2
assert resolve(1,flags=2) == (0, [(0,1)], (result,1))
print("Packaged DNS family selection, result mapping and no plaintext fallback passed")
