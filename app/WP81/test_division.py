"""Check libgcc entry matching and ARM to Thumb returns in a built Phone APPX.
Pass the package and a matching lld-link /map file. Requires cc, pefile and unicorn.
"""
import ctypes
import io
from pathlib import Path
import random
import struct
import subprocess
import sys
import tempfile
import zipfile

import pefile
from unicorn import Uc, UC_ARCH_ARM, UC_MODE_ARM
from unicorn.arm_const import (UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_SP,
                               UC_ARM_REG_PC, UC_ARM_REG_LR)

arm = Path(__file__).resolve().parents[2] / 'core/src/arm'
with tempfile.TemporaryDirectory() as tmp:
    so = Path(tmp) / 'division.so'
    subprocess.run(['cc', '-shared', '-fPIC', '-I', arm, '-x', 'c', '-', '-o', so],
                   check=True, input=b'''
#include "mg_wp81_div.h"
#include "mg_wp81_translate.h"
int retry(u8 *s, int n, u32 pc, u8 *out) { return wp_retry_block(s,n,pc,out); }
#include "mg_stubs_blob.h"
static void note(void *ctx, u8 *at) {
    u32 off = at - (u8 *)ctx;
    if (off != 0x936cc && off != 0x936f4 && off != 4 && off != 20) abort();
}
int apply(u8 *s, size_t n, u32 *t) {
    return wp_div_patch(s,n,t,0x7faa0000,note,s);
}
int stub(u8 *p, u32 func) {
    memcpy(p,mg_stubs_blob,sizeof(mg_stubs_blob));
    mg_wr32(p+MG_SLOT_ULDIVMOD_OFFSET,func);
    return MG_STUB_ULDIVMOD_OFFSET;
}
''')
    lib = ctypes.CDLL(str(so))
    patch = lib.apply

with zipfile.ZipFile(sys.argv[1]) as package:
    pe = pefile.PE(data=package.read('Megler.exe'))
    code = package.read('android/lib/libcrypto.so')[:0xaef74]
    with zipfile.ZipFile(io.BytesIO(package.read('android/app/webview/webview.apk'))) as webview:
        libweb = webview.read('lib/armeabi-v7a/libwebviewchromium.so')
        div32 = libweb[0xd9d6fc:0xd9d8cc]
        divmod32 = libweb[0xd9d4f8:0xd9d6f8]
symbols = {}
for line in Path(sys.argv[2]).read_text(errors='replace').splitlines():
    fields = line.split()
    if len(fields) >= 3 and fields[1].startswith(('phone_','mg_aeabi_uldivmod','g_aeabi_uidiv')):
        symbols[fields[1]] = int(fields[2],16)
names = ['phone_udiv','phone_sdiv','phone_udivmod','phone_sdivmod']
guest = 0x7fa9a000
stub = ctypes.create_string_buffer(4096)
stub_base = 0x20000000
dest = stub_base + lib.stub(stub,symbols['mg_aeabi_uldivmod']|1) + 1
targets = (ctypes.c_uint32 * 7)(*[symbols[n] | 1 for n in names],dest,symbols['g_aeabi_uidiv']|1,symbols['g_aeabi_uidivmod']|1)
entries = [0x99908,0x9978c,0x99750,0x99714]
expected = bytearray(code)
for start, target in zip(entries,targets):
    struct.pack_into('<II',expected,start-0x6000,0xe51ff004,target)
entry_offset = 0x996c8
pos = entry_offset - 0x6000
assert code[pos:pos+12] == bytes.fromhex('000053e3000052030400001a')
struct.pack_into('<II',expected,pos,0xe51ff004,guest+entry_offset+33)
struct.pack_into('<IIIII',expected,pos+32,0xb90bb912,0xf004f8df,0xf004f8df,guest+entry_offset+12,dest)
assert code[0x939b4:0x939bc] == bytes.fromhex('062096e00730a7e0')
buf = ctypes.create_string_buffer(code)
assert patch(buf,len(code),targets) == 31 and buf.raw[:-1] == expected
assert patch(buf,len(code),targets) == 0
buf = ctypes.create_string_buffer(code)
buf[0x939b4] = 0
assert patch(buf,len(code),targets) == 30
assert patch(buf,59,targets) == 0

u = Uc(UC_ARCH_ARM,UC_MODE_ARM)
base = pe.OPTIONAL_HEADER.ImageBase
image = pe.get_memory_mapped_image()
u.mem_map(base,(len(image)+4095)&~4095)
u.mem_write(base,image)
u.mem_map(stub_base,len(stub))
u.mem_write(stub_base,stub.raw)
u.mem_map(guest,0xc0000)
u.mem_write(guest+0x6000,bytes(expected))
sp, stop = 0x10008000,0x10000000
u.mem_map(stop,0x10000)
rng = random.Random(95712)
mask = (1<<64)-1
cases = [(0,1),(mask,3),(1<<63,mask),(mask,1<<32),(7,11),(17,0)]
cases += [(rng.getrandbits(64),rng.getrandbits(rng.randint(1,64))) for _ in range(500)]
for k, entry in enumerate(entries):
    for a,b in cases:
        u.reg_write(UC_ARM_REG_SP,sp)
        u.reg_write(UC_ARM_REG_LR,stop)
        u.mem_write(sp,struct.pack('<IQ',sp+8 if k>=2 else 1,0))
        for i,v in enumerate(struct.unpack('<IIII',struct.pack('<QQ',a,b))):
            u.reg_write(UC_ARM_REG_R0+i,v)
        if k%2:
            a,b = struct.unpack('<qq',struct.pack('<QQ',a,b))
        q = abs(a)//abs(b) if b else 0
        if (a<0)!=(b<0):
            q = -q
        r = a-q*b if b else 0
        u.emu_start(guest+entry,stop,count=4096)
        assert u.reg_read(UC_ARM_REG_PC)==stop and u.reg_read(UC_ARM_REG_SP)==sp
        assert u.reg_read(UC_ARM_REG_R0)|(u.reg_read(UC_ARM_REG_R1)<<32)==q&mask
        if k>=2:
            assert int.from_bytes(u.mem_read(sp+8,8),'little')==r&mask
buf = ctypes.create_string_buffer(code)
buf[pos] = 1
assert patch(buf,len(code),targets)==15
assert buf.raw[pos+1:pos+60]==code[pos+1:pos+60]
# Use the screenshot's arguments, both divisor halves and both return modes.
calls = 0
for a,b in [(42,40),(mask,1<<32),(mask,mask),(0,0)] + cases:
    for thumb in (0,1):
        u.reg_write(UC_ARM_REG_SP,sp)
        u.reg_write(UC_ARM_REG_LR,stop|thumb)
        for i,v in enumerate(struct.unpack('<IIII',struct.pack('<QQ',a,b))):
            u.reg_write(UC_ARM_REG_R0+i,v)
        # Zero must reach the original __aeabi_ldiv0 PLT entry.
        end = stop if b else guest+0x259c4
        u.emu_start(guest+entry_offset,end,count=4096)
        assert u.reg_read(UC_ARM_REG_PC)==end and u.reg_read(UC_ARM_REG_SP)==sp
        result = [u.reg_read(UC_ARM_REG_R0+i) for i in range(4)]
        if b:
            assert (result[0]|result[1]<<32,result[2]|result[3]<<32)==divmod(a,b)
        else:
            assert result[:2]==([0xffffffff]*2 if a else [0,0])
        calls += 1
print(len(cases)*4,'helper calls and',calls,'EABI calls passed')

# Replay the actual Thumb BLX from CBS_asn1_oid_to_text via the ELF PLT.
u.mem_write(guest+0xbf304,struct.pack('<I',guest+entry_offset))
u.reg_write(UC_ARM_REG_SP,sp)
u.reg_write(UC_ARM_REG_R0+5,42)
u.reg_write(UC_ARM_REG_R0+4,0)
u.emu_start(guest+0x31fe9,guest+0x31ff4,count=4096)
assert u.reg_read(UC_ARM_REG_PC)==0x7facbff4
assert u.reg_read(UC_ARM_REG_SP)==sp
assert [u.reg_read(UC_ARM_REG_R0+i) for i in range(4)]==[1,0,2,0]
print('Certificate parser call returned 42 / 40 = 1 remainder 2')

# WebView and Cronet both showed the same three A32 instructions.
# Check the full compiler-rt body from WebView and both reported inputs.
assert len(div32)==464 and div32[:12]==bytes.fromhex('010051e30b00003a1eff2f01')
buf=ctypes.create_string_buffer(div32)
assert patch(buf,len(div32)-1,targets)==0
buf[460]=0
assert patch(buf,len(div32),targets)==0
buf=ctypes.create_string_buffer(div32)
buf[72+12*17+4]=0
assert patch(buf,len(div32),targets)==0
buf=ctypes.create_string_buffer(div32)
assert patch(buf,len(div32),targets)==32
assert patch(buf,len(div32),targets)==0 and buf.raw[28:-1]==div32[28:]
entry=0x7faa0000
u.mem_write(entry,buf.raw[:-1])
u.ctl_remove_cache(entry,entry+464)
cases32=[(0x1100,0x280),(1000,1000000),(0,0),(0xffffffff,1),(0xffffffff,3)]
cases32+=[(rng.getrandbits(32),rng.getrandbits(rng.randint(1,32))) for _ in range(500)]
for a,b in cases32:
    for thumb in (0,1):
        u.reg_write(UC_ARM_REG_SP,sp)
        u.reg_write(UC_ARM_REG_LR,stop|thumb)
        u.reg_write(UC_ARM_REG_R0,a)
        u.reg_write(UC_ARM_REG_R1,b)
        end=stop if b else entry+56
        u.emu_start(entry,end,count=1024)
        assert u.reg_read(UC_ARM_REG_PC)==end and u.reg_read(UC_ARM_REG_SP)==sp
        assert u.reg_read(UC_ARM_REG_R0)==(a//b if b else a)
print(len(cases32)*2,'compiler-rt 32-bit division calls passed')

# The WebView wrapper also returns the remainder in r1.
assert divmod32[:12]==bytes.fromhex('04e02de504d04de20d20a0e1')
for offset in (12,28,104,504):
    buf=ctypes.create_string_buffer(divmod32)
    buf[offset]=b'\xff' if divmod32[offset]!=255 else b'\0'
    assert patch(buf,len(divmod32),targets)==0
buf=ctypes.create_string_buffer(divmod32)
assert patch(buf,511,targets)==0
assert patch(buf,512,targets)==64
assert patch(buf,512,targets)==0 and buf.raw[28:-1]==divmod32[28:]
u.mem_write(entry,buf.raw[:-1])
u.ctl_remove_cache(entry,entry+512)
for a,b in cases32+[(89,11),(89,0)]:
    for thumb in (0,1):
        u.reg_write(UC_ARM_REG_SP,sp)
        u.reg_write(UC_ARM_REG_LR,stop|thumb)
        u.reg_write(UC_ARM_REG_R0,a)
        u.reg_write(UC_ARM_REG_R1,b)
        end=stop if b else entry+500
        u.emu_start(entry,end,count=1024)
        assert u.reg_read(UC_ARM_REG_PC)==end and u.reg_read(UC_ARM_REG_SP)==sp
        result=u.reg_read(UC_ARM_REG_R0),u.reg_read(UC_ARM_REG_R1)
        assert result==(divmod(a,b) if b else (a,b))
print((len(cases32)+2)*2,'compiler-rt 32-bit quotient and remainder calls passed')

# The signed wrapper calls into the unsigned helper just past the patched
# entry. Interrupt at BL, resume in Thumb and let both ARM routines return.
call=entry+0xddc72c-0xd9d4f8
wrapper=call-0x40
chunk=libweb[0xddc6ec:0xddc74c]
assert chunk[0x40:0x4c]==bytes.fromhex('7803ffeb001096e5c40f20e0')
u.mem_write(wrapper,chunk)
u.ctl_remove_cache(wrapper,wrapper+len(chunk))
tr=ctypes.create_string_buffer(48)
n=lib.retry(chunk[0x40:],4,call,tr)
assert n==16
u.mem_write(stop+0x1000,tr.raw[:n])
signed_cases=[(0x25ad5,0x3ffc),(0,1),(1,-2),(-2,-1),(-100,7),(-(1<<31),3)]
signed_cases += [(rng.randint(-(1<<31),(1<<31)-1),rng.randint(-65536,65535) or 1) for _ in range(128)]
for a,b in signed_cases:
    q=abs(a)//abs(b)
    if (a<0)!=(b<0): q=-q
    for thumb in (0,1):
        u.reg_write(UC_ARM_REG_SP,sp)
        u.reg_write(UC_ARM_REG_LR,stop|thumb)
        u.reg_write(UC_ARM_REG_R0,a&0xffffffff)
        u.reg_write(UC_ARM_REG_R1,b&0xffffffff)
        u.emu_start(wrapper,call,count=32)
        assert u.reg_read(UC_ARM_REG_PC)==call
        u.emu_start(stop+0x1001,stop,count=512)
        assert u.reg_read(UC_ARM_REG_PC)==stop and u.reg_read(UC_ARM_REG_SP)==sp
        assert u.reg_read(UC_ARM_REG_R0)==q&0xffffffff and u.reg_read(UC_ARM_REG_R1)==(a-q*b)&0xffffffff
print(len(signed_cases)*2,'WebView signed calls resumed at +0xddc72c')

# Force a fault at every A32 instruction on the path, including the
# PC-relative computed jump into the unrolled loop. Stop before returning
# to guest execution and compare one native step with its translated block.
from unicorn.arm_const import UC_ARM_REG_CPSR
from unicorn import UC_HOOK_CODE
def stop_on_return(cpu,address,size,unused):
    if not stop+0x1000<=address<stop+0x1020: cpu.emu_stop()
for a,b in ((0x25ad5,0x3ffc),(-7,3),(11,1),(0,23),(0x7fffffff,2)):
    u.reg_write(UC_ARM_REG_CPSR,0x20000010)
    u.reg_write(UC_ARM_REG_SP,sp)
    u.reg_write(UC_ARM_REG_LR,stop|1)
    u.reg_write(UC_ARM_REG_R0,a&0xffffffff)
    u.reg_write(UC_ARM_REG_R1,b&0xffffffff)
    pc=wrapper
    for step in range(256):
        if pc==stop: break
        src=bytes(u.mem_read(pc,4))
        n=lib.retry(src,4,pc,tr)
        assert 0<n<=32,(hex(pc-wrapper+0xddc6ec),src.hex())
        regs=[UC_ARM_REG_R0+i for i in range(13)]+[UC_ARM_REG_LR,UC_ARM_REG_SP,UC_ARM_REG_PC,UC_ARM_REG_CPSR]
        def observed():
            return [u.reg_read(r) for r in regs],bytes(u.mem_read(sp-64,64))
        before=u.context_save()
        saved=bytes(u.mem_read(sp-64,64))
        u.emu_start(pc,stop,count=1)
        want=observed()
        u.context_restore(before)
        u.mem_write(sp-64,saved)
        u.mem_write(stop+0x1000,tr.raw[:n])
        u.ctl_remove_cache(stop+0x1000,stop+0x1020)
        hook=u.hook_add(UC_HOOK_CODE,stop_on_return)
        u.ctl_flush_tb()
        u.emu_start(stop+0x1001,stop,count=8)
        u.hook_del(hook)
        assert observed()==want,(hex(pc-wrapper+0xddc6ec),src.hex(),observed()[0],want[0])
        pc=want[0][-2]
    assert pc==stop
print('Full instruction-by-instruction signed division paths passed')
