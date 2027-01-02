"""Differential ARMv7 tests for the Phone translator. Requires cc and Unicorn."""
import ctypes
from pathlib import Path
import random
import struct
import subprocess
import sys
import tempfile
import zipfile

from unicorn import Uc, UC_ARCH_ARM, UC_MODE_ARM
from unicorn.arm_const import UC_ARM_REG_D0, UC_ARM_REG_FPEXC, UC_ARM_REG_C1_C0_2, UC_ARM_REG_CPSR, UC_ARM_REG_R0, UC_ARM_REG_LR, UC_ARM_REG_PC

arm = Path(__file__).resolve().parents[2] / 'core/src/arm'
with tempfile.TemporaryDirectory() as tmp:
    so = Path(tmp) / 'translate.so'
    subprocess.run(['cc','-shared','-fPIC','-I',arm,'-x','c','-','-o',so],check=True,input=b'''
#define MG_PAGE 4096
#include "mg_wp81_cache.h"
u32 direct(u32 w,u32 pc,u32 flags){return wp_branch_target(w,pc,flags);}
int frame(u8 *s,int n,u32 pc,u8 *t){
    if (!wp_frame_entry(s,n)) return 0;
    wp_frame_stub(t);
    mg_wr32(t+4104,pc+8);
    return 1;
}
#include "mg_wp81_context.h"
u32 divide(u8 *s,int n,u32 pc,mg_addr *regs,u32 *flags){
    return wp_context_div(mg_rd32(s),s,n,pc,regs,flags);
}
u32 step(u32 w,u32 pc,mg_addr *regs,u32 *flags){return wp_context_alu(w,pc,regs,flags);}
int root(u8 *s, int n, u32 pc, u32 base, u32 *address, u8 *t) {
    u64 targets;
    if (!wp_root_test(s,n,pc,base,address,&targets)) return 0;
    wp_root_stub(t);
    memcpy(t+4104,&targets,8);
    return 1;
}
int literal(u8 *image, u32 before, u32 left, u32 pc, u8 *out) {
    u8 consumed;
    return wp_retry_emit(image+before,before,left,pc,out,&consumed);
}
int emit(u8 *s, int n, u8 *t) {return wp_translate(s,n,t);}
int retry(u8 *s, int n, u32 pc, u8 *t) {return wp_retry_block(s,n,pc,t);}
''')
    translator = ctypes.CDLL(str(so))
    emit = translator.emit

rng = random.Random(81)
u = Uc(UC_ARCH_ARM, UC_MODE_ARM)
u.mem_map(0x10000, 0x40000)

u.reg_write(UC_ARM_REG_C1_C0_2, 0xf00000)
u.reg_write(UC_ARM_REG_FPEXC, 0x40000000)
def run(pc, code, values, flags):
    start = pc & ~1
    for i in range(32):
        u.reg_write(UC_ARM_REG_D0+i,0x0102030405060708+i)
    u.mem_write(start, code)
    u.ctl_remove_cache(start,start+1024)
    u.mem_write(0x30000, bytes(range(64)))
    for i,v in enumerate(values):
        u.reg_write(UC_ARM_REG_R0+i,v)
    u.reg_write(UC_ARM_REG_CPSR,flags|0x10)
    u.reg_write(UC_ARM_REG_LR,0x40000)
    u.emu_start(pc,0x40000,count=512)
    assert u.reg_read(UC_ARM_REG_PC)==0x40000
    return ([u.reg_read(UC_ARM_REG_R0+i) for i in range(13)],
            [u.reg_read(UC_ARM_REG_D0+i) for i in range(32)],
            u.reg_read(UC_ARM_REG_CPSR)&0xf0000000, u.mem_read(0x30000,64))

def check(words,expected=True):
    src = struct.pack('<%dI'%len(words),*words)
    out = ctypes.create_string_buffer(768)
    n = emit(src,len(src),out)
    assert bool(n)==expected,src.hex()
    if not n:
        return
    vals = [rng.getrandbits(32) for _ in range(12)]+[0x30000]
    flags = rng.randrange(16)<<28
    assert run(0x10000,src,vals,flags)==run(0x20001,out.raw[:n],vals,flags),(src.hex(),out.raw[:n].hex())

ret = 0xe12fff1e

# Run the original A32 VLDR and its generated Thumb equivalent. Include
# both directions, the high register bit, single and double precision,
# predicates, and literals that overlap the instruction or return word.
def check_literals():
    data = bytearray(bytes(range(256))*9)
    out = ctypes.create_string_buffer(48)
    count = 0
    for pattern in (0xed1f0a00, 0xed5f4b00, 0x0d5ffa00, 0x1d1ffb00):
        for direction in (0, 1 << 23):
            for distance in (0, 1, 2, 3, 92, 255):
                word = pattern | direction | distance
                struct.pack_into('<II', data, 1024, word, ret)
                n = translator.literal(bytes(data), 1024, len(data)-1024, 0x11000, out)
                assert n, hex(word)
                u.mem_write(0x10c00, bytes(data))
                for flags in (0, 0x40000000):
                    direct = run(0x11000, bytes(data[1024:1032]), [0]*13, flags)
                    translated = run(0x20001, out.raw[:n], [0]*13, flags)
                    assert direct == translated, (hex(word), hex(flags))
                    count += 1
    print(count, 'ARM and Thumb floating-point literal comparisons passed')

check_literals()
for _ in range(2000):
    k = rng.choice([0,1,2,3,4,5,6,8,9,10,11,12,13,14,15])
    s = 1 if 8<=k<=11 else rng.randrange(2)
    rn = 0 if k in (13,15) else rng.randrange(12)
    rd = 0 if 8<=k<=11 else rng.randrange(12)
    arg = rng.randrange(128)<<5 | rng.randrange(12)
    if k not in (5,6) and rng.randrange(2):
        arg = 0x02000000 | rng.randrange(256)
    check([rng.randrange(15)<<28 | k<<21 | s<<20 | rn<<16 | rd<<12 | arg,ret])
for op in (0xe30a3fed,0xe3411345,0xe0020190,0xf22a8848,0xf30a8848,0xf42c8a2d,0xf40c8a2d,0xe58c0004,0xe59c0004,0xe5cc0004,0xe5dc0004,
           0xe16f0f11,0xe48c3004,0xe4dc00ff,0xe41c3004,0xe44c3008):
    check([op,ret])
check([0xe3a0000a,0xe2500001,0x1afffffd,ret])
for op in (0xeb000111,0xe59f0000,0xef000000,0xea0000ff,0xf57ff07f,0xe1a0000f):
    check([op,ret],False)
# A Thumb return slot branches via its adjacent literal page without changing flags.
u.mem_write(0x21000,struct.pack('<I',0x10000))
u.mem_write(0x10000,struct.pack('<I',ret))
u.ctl_remove_cache(0x10000,0x10400)
assert run(0x20001,bytes.fromhex('dff8fcff'),list(range(13)),0xb0000000)[:3:2]==(list(range(13)),0xb0000000)
print('ARM/Thumb differential tests and ARM return passed')

# The interrupted LZMA loop has no symbol or usable LR. Replay both paths
# through the original following ARM instruction, including a page crossing.
loop = bytes.fromhex('04 30 81 e4 01 00 50 e2 fc ff ff 1a')
if len(sys.argv)>1:
    with zipfile.ZipFile(sys.argv[1]) as apk:
        util=apk.read('lib/armeabi/libutil.so')
    assert util[0x1a7c:0x1a88]==loop
    loop=util[0x1a7c:0x1a88]
out=ctypes.create_string_buffer(48)
for count in (1,2,1025,0x1e06):
    results=[]
    for thumb in (False,True):
        pc=0x11a7c
        u.mem_write(pc,loop+bytes.fromhex('0100a0e3'))
        u.ctl_remove_cache(pc,pc+16)
        start=pc
        if thumb:
            size=translator.retry(loop,len(loop),pc,out)
            assert size and struct.unpack_from('<I',out.raw,size-4)[0]==pc+12
            u.mem_write(0x20000,out.raw[:size])
            u.ctl_remove_cache(0x20000,0x20020)
            start=0x20001
        u.mem_write(0x2fffc,b'X'*(count*4+8))
        u.reg_write(UC_ARM_REG_CPSR,0x20000010)
        u.reg_write(UC_ARM_REG_LR,0)
        for i,v in enumerate([count,0x30000,0x300,0x400]+list(range(4,13))):
            u.reg_write(UC_ARM_REG_R0+i,v)
        u.emu_start(start,pc+16,count=count*3+10)
        assert u.reg_read(UC_ARM_REG_PC)==pc+16
        assert u.reg_read(UC_ARM_REG_LR)==0
        assert u.mem_read(0x2fffc,count*4+8)==b'XXXX'+struct.pack('<I',0x400)*count+b'XXXX'
        results.append(([u.reg_read(UC_ARM_REG_R0+i) for i in range(13)],u.reg_read(UC_ARM_REG_CPSR)))
    assert results[0]==results[1]
assert translator.retry(loop,4,0x1ffc,out)==12
assert translator.retry(loop,3,0x1ffc,out)==0
for op in (0xe4811004,0xe4a13fff,0xe7f000f0,0xef000000,0xf42f8a2d,0xe59ff000,
           0xe12fff3e,0xe12fff3f,0xe12fff1f,0xf1000000):
    assert translator.retry(struct.pack('<I',op),4,0x10000,out)==0
print('Post-indexed transfers, interrupted fill loop, flags, guards and page boundary passed')

# Compare one interrupted branch at a time, stopping before its destination.
# Include the conditional B and BX from the WebView and Cronet reports.
def branch_result(start, code, flags, end, limit):
    u.mem_write(start&~1,code)
    u.ctl_remove_cache(start&~1,(start&~1)+32)
    u.ctl_remove_cache(0x10f00,0x18100)
    u.reg_write(UC_ARM_REG_CPSR,(flags<<28)|0x10)
    u.reg_write(UC_ARM_REG_LR,0x18001)
    u.reg_write(UC_ARM_REG_R0+1,0x18000)
    u.emu_start(start,end,count=limit)
    return tuple(u.reg_read(reg) for reg in (UC_ARM_REG_PC,UC_ARM_REG_LR,UC_ARM_REG_CPSR))

pc = 0x11000
for cond in range(15):
    for flags in range(16):
        for op in (0x0a00000b,0x0afffffc,0x012fff1e,0x012fff11):
            src = struct.pack('<I',cond<<28 | op)
            n = translator.retry(src,4,pc,out)
            assert 0 < n <= len(out)
            want = branch_result(pc,src,flags,0x40000,1)
            got = branch_result(0x20001,out.raw[:n],flags,want[0],3)
            assert got == want, (src.hex(),flags,got,want,out.raw[:n].hex())
print('960 interrupted branches and interworking returns passed')

# Thumb callers entering an ARM linker veneer, including the libom report.
pc=0x15f3c
for add in (0xe08cf00f,0xe08ff00c):
    for delta in (-0x313c,0x244):
        src=struct.pack('<IIi',0xe59fc000,add,delta)
        assert translator.retry(src,11,pc,out)==0
        assert translator.retry(src[:-4]+b'\x02\0\0\0',12,pc,out)==0
        n=translator.retry(src,12,pc,out)
        assert n==16
        for flags in range(16):
            states=[]
            for start,code in ((pc,src),(0x20001,out.raw[:n])):
                u.reg_write(UC_ARM_REG_R0+12,0)
                state=branch_result(start,code,flags,pc+12+delta,2)
                assert state[0]==pc+12+delta and u.reg_read(UC_ARM_REG_R0+12)==delta&0xffffffff
                states.append(state+tuple(u.reg_read(UC_ARM_REG_R0+i) for i in range(13)))
            assert states[0]==states[1]
print('64 ARM linker veneer comparisons passed')

# A rotated immediate may be re-encoded only when the shifter carry agrees.
for rotation in range(1,16):
    for value in (0,1,6,31,64,127,128,255):
        arg=rotation<<8|value
        full=(value>>(2*rotation))|(value<<(32-2*rotation)&0xffffffff)
        fits=full.bit_length()-(full&-full).bit_length()<8
        check([0xe3a03000|arg,ret],fits)
        check([0xe2922000|arg,ret],fits)
        check([0xe3b03000|arg,ret],fits and full>255)
print('Rotated A32 immediate values and flags passed')

from unicorn.arm_const import UC_ARM_REG_SP
for op in (0xe52de004,0xe49df004,0xe92d4ff0,0xe8bd4ff0,0xe8bd8ff0,0xe24dd004,
           0xe28dd0fc,0xe1a0200d,0xe1a0a00d):
    src=struct.pack('<I',op)
    n=translator.retry(src,4,pc,out)
    assert n
    for target in (0x18000,0x18001):
        states=[]
        for start,code in ((pc,src),(0x20001,out.raw[:n])):
            u.mem_write(0x30000,struct.pack('<I',target)*64)
            u.reg_write(UC_ARM_REG_SP,0x30080)
            for i in range(13):
                u.reg_write(UC_ARM_REG_R0+i,0x11111111*i)
            end=0x18000 if op in (0xe49df004,0xe8bd8ff0) else pc+4
            state=branch_result(start,code,11,end,4)
            assert state[0]==end
            states.append((state,u.reg_read(UC_ARM_REG_SP),u.mem_read(0x30000,256),
                           [u.reg_read(UC_ARM_REG_R0+i) for i in range(13)]))
        assert states[0]==states[1],hex(op)
for op in (0xe92d8001,0xe8bdc001,0xe92d2001,0xe92d0000,0xe28dd001,0xe1a0f00d):
    assert translator.retry(struct.pack('<I',op),4,pc,out)==0
print('Interrupted ARM stack operations and interworking returns passed')

# BL and BLX carry guest return addresses. Check taken and skipped calls,
# signed displacements, interworking and the two BLX halfword alignments.
pc=0x15000
for cond in range(16):
    ops=(0xfa000010,0xfbfffffc) if cond==15 else tuple(
        cond<<28|op for op in (0x0b000010,0x0bfffffc,0x012fff31,0x012fff32))
    for op in ops:
        for flags in range(16):
            src=struct.pack('<I',op)
            n=translator.retry(src,4,pc,out)
            assert 0<n<=len(out)
            u.reg_write(UC_ARM_REG_R0+2,0x18803)
            want=branch_result(pc,src,flags,0x40000,1)
            got=branch_result(0x20001,out.raw[:n],flags,0x40000,4 if cond<14 and want[0]!=pc+4 else 2)
            assert got==want,(hex(op),flags,got,want)
print('ARM linked calls, conditions and interworking passed')

# Opera Mini output byte at offset 0x3fc0. Compare the entire destination
# region, including bytes on both sides of every access.
store=bytes.fromhex('0270cce7')
if len(sys.argv)>1:
    assert util[0x2da0:0x2da4]==store
for rd in (7,14):
    for shift in range(4):
        for kind in (0xe7800000,0xe7900000,0xe7c00000,0xe7d00000):
            op=kind|(12<<16)|(rd<<12)|(shift<<7)|2
            src=struct.pack('<I',op)
            n=translator.retry(src,4,pc,out)
            assert n
            states=[]
            for start,code in ((pc,src),(0x20001,out.raw[:n])):
                u.mem_write(0x33fb0,b'X'*48)
                u.reg_write(UC_ARM_REG_R0+2,0x3fc0>>shift)
                u.reg_write(UC_ARM_REG_R0+7,0x101)
                u.reg_write(UC_ARM_REG_R0+12,0x30000)
                state=branch_result(start,code,2,pc+4,4)
                states.append((state,u.mem_read(0x33fb0,48),[u.reg_read(UC_ARM_REG_R0+i) for i in range(13)]))
                if src==store:
                    assert states[-1][1]==b'X'*16+b'\x01'+b'X'*31
            assert states[0]==states[1],hex(op)
for op in (0xe7cc720f,0xe7cc700f,0xe7cc700d,0xe7cf7002,0xe7ccf002,0xe74c700d):
    assert translator.retry(struct.pack('<I',op),4,pc,out)==0
print('Register-offset loads and stores including Opera Mini libutil+0x2da0 passed')

# Signed and unsigned subword loads, stores and frame-relative addresses.
for op in (0xe1dc70b4,0xe1dc70d5,0xe1dc70f6,0xe1cc70b8,0xe19c70b2,0xe19c70d2,
           0xe19c70f2,0xe18c70b2,0xe28d700c,0xe24d7018,0xe28fcd06,0xe24f300c):
    src=struct.pack('<I',op)
    n=translator.retry(src,4,pc,out)
    assert n,hex(op)
    states=[]
    for start,code in ((pc,src),(0x20001,out.raw[:n])):
        u.mem_write(0x30000,bytes(range(255,191,-1)))
        u.reg_write(UC_ARM_REG_SP,0x30000)
        u.reg_write(UC_ARM_REG_R0+12,0x30000)
        u.reg_write(UC_ARM_REG_R0+2,4)
        u.reg_write(UC_ARM_REG_R0+7,0xdeadbeef)
        state=branch_result(start,code,3,pc+4,4)
        states.append((state,u.mem_read(0x30000,64),[u.reg_read(UC_ARM_REG_R0+i) for i in range(13)]))
    assert states[0]==states[1],hex(op)
print('Subword transfers and relative addresses passed')

# Rive FileAssetLoader and WebView. Exercise relocated code with the actual
# guest addresses and offsets, changing inputs without translating again.
for pc,op,reg,offset in ((0x7a3e2118,0xe79f1001,1,0x362d00),
                         (0x60530180,0xe08cc00f,12,0x2830d08),
                         (0x57123450,0xe08f6007,7,0x120),
                         (0x54123450,0xe7df5004,4,0x100),
                         (0x50123450,0xe59f1060,1,0x60),
                         (0x52123450,0xe51f2080,2,-0x80)):
    branch=reg==12
    src=struct.pack('<I',op)+(bytes.fromhex('1cff2fe1') if branch else b'')
    u.mem_map(pc&~4095,4096)
    target=pc+8+offset
    if target>>12!=pc>>12:
        u.mem_map(target&~4095,4096)
    n=translator.retry(src,len(src),pc,out)
    assert 0<n<=32,hex(op)
    for flags in range(16):
        delta=4*(flags%2) if op&0x02000000 or branch else 0
        end=target+delta if branch else pc+4
        states=[]
        for start,code in ((pc,src),(0x20001,out.raw[:n])):
            u.mem_write(target+delta,struct.pack('<I',0xdecafee0+flags))
            u.mem_write(start&~1,code)
            u.ctl_flush_tb()
            u.reg_write(UC_ARM_REG_CPSR,(flags<<28)|0x10)
            for i in range(13):
                u.reg_write(UC_ARM_REG_R0+i,0x11111111*i)
            u.reg_write(UC_ARM_REG_R0+reg,(offset+delta)&0xffffffff)
            u.emu_start(start,end,count=8)
            assert u.reg_read(UC_ARM_REG_PC)==end
            states.append([u.reg_read(r) for r in [UC_ARM_REG_CPSR,UC_ARM_REG_LR,UC_ARM_REG_SP]
                           +list(range(UC_ARM_REG_R0,UC_ARM_REG_R0+13))])
        assert states[0]==states[1],(hex(op),flags,states)
for op in (0xe79f1f01,0xe79fd001,0xe79f100f,0xe09cc00f,0xe08cf00f,0xe5bf1004):
    assert translator.retry(struct.pack('<I',op),4,pc,out)==0,hex(op)
print('Rive and WebView PC-relative transfers, repeated inputs and flags passed')

# WebView +0xb8a5e4 was interrupted at VTBL.8. Compare the actual vector
# state as well as the return address, NZCV, stack and writeback registers.
from unicorn.arm_const import UC_ARM_REG_FPSCR
pc=0x11000
vector=bytes.fromhex('09b9b0f3 546106f3 0289b6f3 0399b6f3')
for src in [vector[:4],vector,vector*2,bytes.fromhex('2d8a24f4'),bytes.fromhex('cf0a20f4'),
            bytes.fromhex('cf0a01f4'),bytes.fromhex('088b2ded'),bytes.fromhex('088bbdec')]:
    n=translator.retry(src,len(src),pc,out)
    used=min(24,len(src))
    assert n==used+8 and n<=32,(src.hex(),n)
    for flags in range(16):
        ds=[rng.getrandbits(64) for i in range(32)]
        ds[9]=int.from_bytes(bytes([flags,1,8,15,16,0,0xff,7]),'little')
        states=[]
        for start,code in ((pc,src),(0x20001,out.raw[:n])):
            u.mem_write(start&~1,code)
            u.mem_write(0x30000,bytes(range(256)))
            u.ctl_flush_tb()
            u.reg_write(UC_ARM_REG_CPSR,(flags<<28)|0x10)
            u.reg_write(UC_ARM_REG_FPSCR,0)
            u.reg_write(UC_ARM_REG_SP,0x30080)
            for i in range(13): u.reg_write(UC_ARM_REG_R0+i,0x30000)
            for i,d in enumerate(ds): u.reg_write(UC_ARM_REG_D0+i,d)
            u.emu_start(start,pc+used,count=8)
            assert u.reg_read(UC_ARM_REG_PC)==pc+used
            states.append(([u.reg_read(reg) for reg in [UC_ARM_REG_CPSR,UC_ARM_REG_FPSCR,
                            UC_ARM_REG_SP,UC_ARM_REG_LR]+[UC_ARM_REG_D0+i for i in range(32)]
                            +[UC_ARM_REG_R0+i for i in range(13)]],u.mem_read(0x30000,256)))
        assert states[0]==states[1],(src.hex(),flags)
assert translator.retry(vector,4,0x1ffc,out)==12
assert translator.retry(vector,3,0x1ffc,out)==0
for op in (0xed2d8b01,0xed2d8b00,0xecbd8b22,0xecfdfb04,0xf57ff07f):
    assert not translator.retry(struct.pack('<I',op),4,pc,out)
print('WebView VTBL, NEON transfers, VPUSH/VPOP and page boundaries passed')

# .18 reports from WebView and libsqliteJni. Check the entire register
# file and memory, including the base after post-index and the loop exit.
stack_fill=bytes.fromhex('080badec 09005de1 fcffff1a')
compare=bytes.fromhex('300b41ec 400bf5ee 10faf1ee')
for src in [stack_fill,stack_fill[:4],stack_fill[4:8],compare,compare[:4],compare[4:8],compare[8:]] + [
        struct.pack('<I',op) for op in (0xf46e0aad,0xed8c0b00,0xe51b300c,0xe1a0d009,0xe6832006,
        0xe6032106,0xe6d32006,0xe6132086,0xe6432006,0xe5432008,0xed932a00,0xecb30a04,
        0xe89b4800,0xe2e11000,0xe2e24000,0xec510b30,0xeef10b60)]:
    n=translator.retry(src,len(src),pc,out)
    assert 0<n<=32,src.hex()
    for flags in range(16):
        ds=[rng.getrandbits(64) for i in range(32)]
        states=[]
        for start,code in ((pc,src),(0x20001,out.raw[:n])):
            u.mem_write(start&~1,code)
            u.mem_write(0x30000,bytes(range(256)))
            u.ctl_flush_tb()
            u.reg_write(UC_ARM_REG_CPSR,(flags<<28)|0x10)
            u.reg_write(UC_ARM_REG_FPSCR,((flags^15)<<28))
            u.reg_write(UC_ARM_REG_SP,0x30000)
            u.reg_write(UC_ARM_REG_LR,0x30000)
            for i,value in enumerate([0,[0,0x416312d0,0xc00a0000][flags%3],0x76543210,0x30080,
                                      4,5,0x4b0,7,8,0x30060,10,0x30080,0x30040]):
                u.reg_write(UC_ARM_REG_R0+i,value)
            for i,d in enumerate(ds): u.reg_write(UC_ARM_REG_D0+i,d)
            u.emu_start(start,pc+len(src),count=16)
            assert u.reg_read(UC_ARM_REG_PC)==pc+len(src),src.hex()
            states.append(([u.reg_read(reg) for reg in [UC_ARM_REG_CPSR,UC_ARM_REG_FPSCR,
                            UC_ARM_REG_SP,UC_ARM_REG_LR]+[UC_ARM_REG_D0+i for i in range(32)]
                            +[UC_ARM_REG_R0+i for i in range(13)]],u.mem_read(0x30000,256)))
        assert states[0]==states[1],(src.hex(),flags)
for op in (0xe693208f,0xe6833006,0xe683200f,0xe683200d,0xe693f006,0xed9f0b00,0xec4f0b30,
           0xec511b30,0xeee1fa10,0xeef00a10,0xe51ff100,0xe8bb0800,0xe89b2800,0xe2e1f000,0xf4d0f010):
    assert not translator.retry(struct.pack('<I',op),4,pc,out),hex(op)
assert translator.retry(stack_fill,8,0x1ff8,out)==12
print('WebView VFP, stack fill, NEON through LR and SQLite post-index transfers passed')

# Check new encodings against A32 from the same initial state. Include
# both outcomes of predicated instructions, aliasing, and large offsets.
cases = [
    0xe758f017,0xe750f013,0xe751f211,0xe750fa17,0xe752f211,0xe758f037,
    0xe7581017,0xe75810f7,0x1758f037,0x07581037,0xe75122d1,
    0xe24bd01c,0x124bd010,0xe1a0e00f,0xe1a0e00d,0xe2ac4000,0xe2d12000,0xe2f32000,
    0xe10885ea,0xe10775aa,0xe10775ca,0xe166098a,0xe6af7656,0xe10e7057,0xe10f1000,
    0xe1a01511,0xe1b03c10,0xe0297098,0xe0645496,0xe0804c96,0xe0a13c96,0xe0e10596,0xe0c72998,
    0xe7d1201f,0xe7d14517,0xe7e43151,0xe7afb656,0xe6ff2073,0xe6f66479,0xe6bf8f38,0xe6ffef3e,
    0xee0eca10,0xeea00b30,0xee2dab10,0xee98cbb0,0xeefc4bb0,0xf57ff05f,0xe320f000,
    0xe92d6000,0xe92dffff,0xe8a0000e,0xe98d0009,0xe99d0280,0x18bd4c10,0xe9190003,
    0xe818000a,0xe8010028,0xe9b4000e,0x09a40006,0xe89b0800,0xe49d5004,
    0xe14b01bc,0xe1f010d1,0xe1cd40f0,0xe1cd40d0,0xe5a211f8,0xe5106104,0xe4813fff,
    0xe5b0100c,0xe50a5f7b,0xe51a3e6b,0xe484d004,0x159f0034,0xeddf0b0c,0x0ddf6bb3,
    0xf7d4f102,0xe7b31104,0xe7f10080,0xe7900202,0xe7cc7202,0xe74c7002,0xe7001106,
    0xe6990100,0xe6d70000,0xe1bc30d3,0xe11710f0,0xe1a510b0,0xe7d001a5,
]
registers = [UC_ARM_REG_R0+i for i in range(13)]+[UC_ARM_REG_SP,UC_ARM_REG_LR]
memory = rng.randbytes(0x10000)
for op in cases:
    src=struct.pack('<I',op)
    if op in (0xeddf0b0c,0x0ddf6bb3): src+=rng.randbytes(12+4*(op&255))
    n=translator.retry(src,len(src),pc,out)
    assert 0<n<=48,hex(op)
    for flags in (0,3,7,10,12,15):
        values=[0x38000+i*16 for i in range(15)]
        if op in (0xe7b31104,0xf7d4f102): values[op&15]=4
        if op in cases[cases.index(0xe7f10080):]: values[op&15]=4
        if op==0xe6d70000: values[0]=4
        if op==0xe6990100: values[0]=4
        if op in cases[:cases.index(0xe92d6000)]: values=[rng.getrandbits(32)&~3 for i in range(15)]
        ds=[rng.getrandbits(64) for i in range(32)]
        states=[]
        for start,code in ((pc,src),(0x20001,out.raw[:n])):
            u.mem_write(pc,src+bytes(256))
            u.mem_write(start&~1,code)
            u.mem_write(0x30000,memory)
            u.ctl_flush_tb()
            u.reg_write(UC_ARM_REG_CPSR,(flags<<28)|0x10)
            u.reg_write(UC_ARM_REG_FPSCR,0)
            for r,value in zip(registers,values): u.reg_write(r,value)
            for i,value in enumerate(ds): u.reg_write(UC_ARM_REG_D0+i,value)
            try: u.emu_start(start,pc+4,count=16)
            except Exception as e: raise RuntimeError((hex(op),hex(start),code.hex())) from e
            assert u.reg_read(UC_ARM_REG_PC)==pc+4,hex(op)
            states.append(([u.reg_read(r) for r in registers+[UC_ARM_REG_CPSR,UC_ARM_REG_FPSCR]+
                          [UC_ARM_REG_D0+i for i in range(32)]],u.mem_read(0x30000,len(memory))))
        assert states[0]==states[1],(hex(op),flags,out.raw[:n].hex(),[(i,a,b) for i,(a,b) in
                  enumerate(zip(states[0][0],states[1][0])) if a!=b],states[0][1]!=states[1][1])
print(len(cases)*6,'additional ARM/Thumb register, memory and vector comparisons passed')

# Exercise the context helper independently of whether a shorter Thumb
# encoding exists. Test zero, word-sized and over-wide shifts with carry.
translator.step.restype=ctypes.c_uint32
# libom.so+0x72630 and libmini.so+0x3b1fa0 in Opera Mini 99.9.
for op in (0xe7c3d01f, 0x17c3d01f, 0xe12fff3e, 0x012fff3e):
    for lr in (0x18000, 0x18003):
        for z in (0, 1):
            vals=[rng.getrandbits(32) for _ in range(13)]+[0x38ffc,lr]
            flags=ctypes.c_uint32((z<<30)|0x10)
            regs=(ctypes.c_size_t*16)(*vals)
            u.mem_write(pc,struct.pack('<I',op))
            u.ctl_remove_cache(pc,pc+4)
            u.reg_write(UC_ARM_REG_CPSR,flags.value)
            for r,v in zip(registers,vals): u.reg_write(r,v)
            u.emu_start(pc,pc+4,count=1)
            end=translator.step(op,pc,regs,ctypes.byref(flags))
            cpsr=u.reg_read(UC_ARM_REG_CPSR)
            assert end==u.reg_read(UC_ARM_REG_PC)|((cpsr>>5)&1)
            assert flags.value==cpsr&~32 and list(regs[:15])==[u.reg_read(r) for r in registers]
print('Opera Mini stack alignment and BLX LR passed')
for i in range(4096):
    k=i%16
    pred=(i//16)%15
    test=8<=k<=11
    rd=0 if test else 3
    rn=0 if k in (13,15) else 1
    arg=rng.choice([0x2000000|rng.getrandbits(12),rng.getrandbits(7)<<5|2,0x412|(rng.randrange(4)<<5)])
    op=(pred<<28)|(k<<21)|((test or rng.randrange(2))<<20)|(rn<<16)|(rd<<12)|arg
    if i<4: op=[0xe081f000,0xe3cdd007,0xe08dd103,0xe24bd01c][i]
    vals=[rng.getrandbits(32) for _ in range(15)]
    vals[4]=rng.choice([0,1,7,31,32,33,63,64,255,256])
    if i==0: vals[:2]=[0x4000,0x14000]
    flags=ctypes.c_uint32((rng.randrange(16)<<28)|0x10)
    regs=(ctypes.c_size_t*16)(*vals)
    u.mem_write(pc,struct.pack('<I',op))
    u.ctl_remove_cache(pc,pc+4)
    u.reg_write(UC_ARM_REG_CPSR,flags.value)
    for r,v in zip(registers,vals): u.reg_write(r,v)
    u.emu_start(pc,0x18000 if i==0 else pc+4,count=1)
    end=translator.step(op,pc,regs,ctypes.byref(flags))
    assert (end,flags.value,list(regs[:15]))==(u.reg_read(UC_ARM_REG_PC),u.reg_read(UC_ARM_REG_CPSR),
            [u.reg_read(r) for r in registers]),(i,hex(op),hex(flags.value),hex(u.reg_read(UC_ARM_REG_CPSR)))
print('4096 ARM context comparisons passed')

# RedReader .25, WebView UDIV and MLS. Compare the saved state with a
# CPU that supports A32 division, including operand aliasing and conditions.
from unicorn.arm_const import UC_CPU_ARM_CORTEX_A15
ref=Uc(UC_ARCH_ARM,UC_MODE_ARM)
ref.ctl_set_cpu_model(UC_CPU_ARM_CORTEX_A15)
pc=0x747a9a08
ref.mem_map(pc&~4095,4096)
translator.divide.restype=ctypes.c_uint32
def divide_test(words,values,cpsr):
    src=struct.pack('<%dI'%len(words),*words)
    regs=(ctypes.c_size_t*16)(*values)
    flags=ctypes.c_uint32(cpsr)
    end=translator.divide(src,len(src),pc,regs,ctypes.byref(flags))
    assert end in (pc+4,pc+8) and end<=pc+len(src)
    ref.mem_write(pc,src)
    ref.ctl_remove_cache(pc,pc+8)
    ref.reg_write(UC_ARM_REG_CPSR,cpsr)
    for r,v in zip(registers,values): ref.reg_write(r,v)
    ref.emu_start(pc,end,count=2)
    assert (end,flags.value,list(regs[:15]))==(ref.reg_read(UC_ARM_REG_PC),ref.reg_read(UC_ARM_REG_CPSR),
            [ref.reg_read(r) for r in registers]),src.hex()
    return end,regs[9],regs[5]

report=[0x7806dce1,0x7806f435,12,0xa10,12,0x75adeb11,0x780657a1,0x7806dce1,
        0x1420,11,0x7aa44fff,0x0cebdcd8,0x5fa2a9e0,0x0cebdccc,0x5faf79f8]
assert divide_test([0xe739f213,0xe0653299],report,0x20000010)==(pc+8,214,8)
for after in ([],[0xe0653298],[0x10653299],[0xe06f3299],[0xe5912007]):
    assert divide_test([0xe739f213]+after,report,0x20000010)==(pc+4,214,report[5])
for i in range(2048):
    cond=(i%15)<<28
    a,b,d,r=[rng.randrange(13) for _ in range(4)]
    vals=[rng.getrandbits(32) for _ in range(15)]
    if i%5==0: vals[b]=0
    if i%7==0: vals[a],vals[b]=0x80000000,0xffffffff
    op=cond|0x0710f010|((i&1)<<21)|(d<<16)|(b<<8)|a
    mls=cond|0x00600090|(r<<16)|(a<<12)|(b<<8)|d
    divide_test([op,mls],vals,(rng.randrange(16)<<28)|0x10)
for op in (0xf739f213,0xe73ff213,0xe739ff13,0xe739f21f,0xe739f233):
    regs=(ctypes.c_size_t*16)(*report)
    flags=ctypes.c_uint32(0x20000010)
    assert not translator.divide(struct.pack('<I',op),4,pc,regs,ctypes.byref(flags))
    assert list(regs[:15])==report and flags.value==0x20000010
print('RedReader UDIV/MLS and 2048 randomized ARM divide comparisons passed')

# .20 crash at a PC outside the ELF images. Reuse one translation with
# changing table entries. Compare the entire core state at the callee.
pc = 0x7a0426b0
u.mem_map(pc&~4095,4096)
u.mem_map(0x7ac07000,4096)
values = [0x795c90a5,1,0x30,0x7af40039,0x795c6995,0x795c9849,0x7a0d8f99,
          0x7aecd671,0x0e1beda4,0x0e0e7368,0x7ac04fff,0x0e1bedec,0x29f1,0x0e1bedb0,0x7a04267c]
out = ctypes.create_string_buffer(48)
for shift in range(4):
    src = struct.pack('<II',0xe79ac00c | shift<<7,0xe12fff3c)
    values[10] = 0x7ac079f0 - (values[12]<<shift)
    assert translator.retry(src,4,0x1ffc,out)==12
    n = translator.retry(src,8,pc,out)
    assert n==16
    for target in (0x18000,0x18101,0x18200):
        u.mem_write(0x7ac079f0,struct.pack('<I',target))
        states = []
        for start,code in ((pc,src),(0x20001,out.raw[:n])):
            u.mem_write(start&~1,code)
            u.ctl_flush_tb()
            u.reg_write(UC_ARM_REG_CPSR,0x20000010)
            for r,v in zip(registers,values): u.reg_write(r,v)
            u.emu_start(start,target&~1,count=8)
            assert u.reg_read(UC_ARM_REG_PC)==target&~1
            assert u.reg_read(UC_ARM_REG_LR)==pc+8
            states.append([u.reg_read(r) for r in registers+[UC_ARM_REG_CPSR]])
        assert states[0]==states[1],(shift,target,states)
print('WebView dispatch passed 12 ARM/Thumb comparisons with changing table entries')

# .21 WebView generated code. Exercise the read and both branch paths.
for pc,base,load,branch,r0 in [
        (0x785f0480,0x7ae04fff,0xe51aceab,0x0a00000d,0x7adc0039),
        (0x7a5e9540,0x7ae8cfff,0xe51aceb3,0x1a000000,0x7adc007d)]:
    u.mem_map(pc&~4095,4096)
    addr = base-(load&4095)
    u.mem_map(addr&~4095,4096)
    out = ctypes.create_string_buffer(4112)
    effective = ctypes.c_uint32()
    src = struct.pack('<III',load,0xe150000c,branch)
    def root(data):
        return translator.root(data,len(data),pc,base,ctypes.byref(effective),out)
    assert not root(src[:8])
    for i in (3,4,11):
        changed = bytearray(src)
        changed[i] ^= 2
        assert not root(bytes(changed))
    assert root(src) and effective.value==addr
    for value in (r0,r0-1,r0+1,0,0xffffffff,0x80000000):
        u.mem_write(addr,struct.pack('<I',value))
        target=pc+16+(branch&0xffffff)*4 if ((value==r0) != bool(branch>>28)) else pc+12
        states = []
        for start,code in ((pc,src),(0x20001,out.raw)):
            u.mem_write(start&~1,code)
            u.ctl_flush_tb()
            u.reg_write(UC_ARM_REG_CPSR,0x80000010)
            for r,v in zip(registers,values): u.reg_write(r,v)
            u.reg_write(UC_ARM_REG_R0,r0)
            u.reg_write(UC_ARM_REG_R0+10,base)
            if start!=pc: u.reg_write(UC_ARM_REG_R0+12,effective.value)
            u.emu_start(start,target,count=6)
            assert u.reg_read(UC_ARM_REG_PC)==target
            states.append([u.reg_read(r) for r in registers+[UC_ARM_REG_CPSR]])
        assert states[0]==states[1],(hex(load),states)
print('WebView root table comparisons, conditions and both continuations passed')

# .23 reports. Compare the compact slots against the actual A32 instructions.
for cond in range(15):
    for flags in range(16):
        for delta in (1,0xfffffa,0x340):
            op=(cond<<28)|0x0a000000|delta
            want=branch_result(0x11000,struct.pack('<I',op),flags,0x40000,1)
            assert translator.direct(op,0x11000,flags<<28)==want[0]
assert translator.direct(0xfa000001,0x11000,0)==0
assert translator.direct(0xeb000001,0x11000,0)==0
assert translator.direct(0x0a000001,0x5fa2ed00,0x20000010)==0x5fa2ed04
sequence=bytes.fromhex('00482de90db0a0e14020a0e3')
stub=ctypes.create_string_buffer(8192)
assert not translator.frame(sequence,4,0x11000,stub)
assert not translator.frame(sequence[:4]+bytes(4),8,0x11000,stub)
assert translator.frame(sequence,12,0x11000,stub)
for flags in range(16):
    states=[]
    for start,code in ((0x11000,sequence),(0x20001,stub.raw)):
        u.mem_write(0x30000,bytes(128))
        u.reg_write(UC_ARM_REG_SP,0x30080)
        u.reg_write(UC_ARM_REG_R0+11,0xe4ad764)
        state=branch_result(start,code,flags,0x11008,4)
        states.append((state,u.reg_read(UC_ARM_REG_SP),u.reg_read(UC_ARM_REG_R0+11),u.mem_read(0x30000,128)))
    assert states[0]==states[1]
print('RedReader branch and Instagram Lite frame slots passed')
