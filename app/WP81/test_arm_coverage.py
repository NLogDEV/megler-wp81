"""Check A32 fallback selection against local ARM ELF files (requires pyelftools and Unicorn).

Mapping symbols are authoritative for the non-stripped SQLite builds. For
stripped WebView 128, follow direct control flow from known A32 sites and
function prologues. This measures dispatch coverage, not runtime execution.
"""
import ctypes
import hashlib
from pathlib import Path
import re
import struct
import subprocess
import sys
import tempfile

from elftools.elf.elffile import ELFFile

arm = Path(__file__).resolve().parents[2] / 'core/src/arm'
web128 = 'eb928f088f16e45e53b3f48e9d2e42e67c863bf09a9d76930d5fb8389c71585e'
with tempfile.TemporaryDirectory() as tmp:
    so = Path(tmp) / 'coverage.so'
    subprocess.run(['cc','-O2','-shared','-fPIC','-I',arm,'-x','c','-','-o',so],check=True,input=b'''
#define MG_PAGE 4096
#include "mg_wp81_cache.h"
#include "mg_wp81_context.h"
int retry(const u8 *src, u32 left, u32 pc, u8 *out) {return wp_retry_block(src,left,pc,out);}
void scan(const u8 *src, u32 pc, u32 size, u8 *result) {
    u8 buf[WP_RETRY_BYTES];
    for (u32 i=0;i+4<=size;i+=4) {
        mg_addr r[16];
        for (int j=0;j<16;j++) r[j]=0x31000+4*j;
        u32 flags=0;
        u32 w=mg_rd32(src+i);
        size_t left=wp_float_literal(w)?size-i:4;
        u8 consumed;
        size_t len=wp_retry_emit(src+i,i,left,pc+i,buf,&consumed);
        result[i/4]=len && len<=sizeof(buf)?1:wp_context_alu(w,pc+i,r,&flags)?2:0;
    }
}
''')
    lib = ctypes.CDLL(str(so))


def mapped(elf, section):
    base=section['sh_addr']
    end=base+section['sh_size']
    marks=sorted((s['st_value'],s.name[:2]) for s in elf.get_section_by_name('.symtab').iter_symbols()
                 if s.name[:2] in ('$a','$t','$d') and base<=s['st_value']<end)
    if not marks:
        raise ValueError('No ARM mapping symbols')
    for (lo,kind),(hi,_) in zip(marks,marks[1:]+[(end,'')]):
        if kind=='$a':
            yield from range(lo-base,hi-base,4)


def webview(text,base):
    # Seed from the reported A32 PCs, disassembled routines and common
    # A32 prologues. Avoid interpreting the large Thumb body as ARM.
    roots=[0xb80200,0xb80260,0xb83000,0xb852e4,0xb8810c,0xb8a5e4,0xb8c010,
           0xb8c138,0xc36820,0xd20284,0xd9af58,0xd9c620,0xd9d6fc,0xd9da80,0xdfb274,0x1b50180]
    pending=[pc-base for pc in roots]
    for lo,hi in ((0xb80200,0xd9af80),(0xd9c620,0xd9dc40)):
        for at in range(lo-base,hi-base,4):
            word=struct.unpack_from('<I',text,at)[0]
            if word>>16 in (0xe92d,0xed2d) or word==0xe1a0c00d:
                pending.append(at)
    # Linker veneers may be embedded anywhere between Thumb functions.
    for match in re.finditer(b'\x0f\xc0\x8c\xe0\x1c\xff\x2f\xe1',text):
        if match.start()%4==0:
            pending.append(match.start())
    seen=set()
    literals=set()
    while pending:
        at=pending.pop()
        while 0<=at<=len(text)-4 and at not in seen:
            w=struct.unpack_from('<I',text,at)[0]
            if w in (0xcccccccc,0xd4d4d4d4,0xefffffff,0xe1200070): break
            seen.add(at)
            if w&0x0f7f0000==0x051f0000:
                literals.add(at+8+(w&4095)*(1 if w&0x800000 else -1))
            if w>>28!=15 and (w>>25)&7==5:
                pending.append(at+8+4*((w&0x7fffff)-(w&0x800000)))
                if w>>24==0xea: break
            if (w&0xfffffff0==0xe12fff10 or w&0xfe108000==0xe8108000 or
                w&0xfc10f000==0xe410f000 or w&0xfffffff0==0xe1a0f000 or
                w&0xfff0f000==0xe080f000): break
            at+=4
    yield from seen-literals


def report(section, offsets):
    data=section.data()
    base=section['sh_addr']
    out=ctypes.create_string_buffer(len(data)//4)
    lib.scan(data,base,len(data),out)
    results=out.raw
    counts=[0,0,0]
    for off in offsets:
        k=results[off//4]
        if not k and counts[0]<8:
            print('  uncovered',hex(base+off),data[off:off+4].hex())
        counts[k]+=1
    print(section.name,sum(counts),'sites,',counts[1],'Thumb,',counts[2],'context,',counts[0],'uncovered')
    return counts[0]


def sqlite_calls(elf):
    """Execute selected public SQLite calls directly, then force Thumb at each instruction."""
    from unicorn import Uc, UC_ARCH_ARM, UC_MODE_ARM, UC_HOOK_CODE
    from unicorn.arm_const import UC_ARM_REG_R0, UC_ARM_REG_LR, UC_ARM_REG_SP, UC_ARM_REG_PC, UC_ARM_REG_CPSR

    base, data, stop, stub = 0x100000, 0x400000, 0x410000, 0x420000
    u=Uc(UC_ARCH_ARM,UC_MODE_ARM)
    u.mem_map(base,0x330000)
    for seg in elf.iter_segments():
        if seg['p_type']=='PT_LOAD':
            assert seg['p_vaddr']+seg['p_memsz']<=data-base
            u.mem_write(base+seg['p_vaddr'],seg.data())
    symbols={sym.name:base+sym['st_value'] for sym in elf.get_section_by_name('.dynsym').iter_symbols()}
    regs=[UC_ARM_REG_R0+i for i in range(13)]+[UC_ARM_REG_SP,UC_ARM_REG_LR,UC_ARM_REG_CPSR]
    out=ctypes.create_string_buffer(48)
    def boundary(cpu,addr,size,user):
        cpu.emu_stop()
    calls=[('sqlite3_libversion_number',0,0,0),('sqlite3_threadsafe',0,0,0),
           ('sqlite3_changes',data,0,0),('sqlite3_column_count',data,0,0),
           ('sqlite3_column_count',0,0,0),('sqlite3_get_autocommit',data,0,0),
           ('sqlite3_last_insert_rowid',data,0,0),('sqlite3_value_type',data,0,0)]
    for name in ('sqlite3_stricmp','sqlite3_strnicmp'):
        for a,b in [(0,0),(0,data),(data,0),(data,data),(data,data+256),(data,data+512)]:
            calls.append((name,a,b,12))
    u.mem_write(data,bytes(range(256))*3)
    u.mem_write(data,b'Megler arm\0')
    u.mem_write(data+256,b'mEglEr ARM\0')
    u.mem_write(data+512,b'megler app\0')
    for name,a,b,n in calls:
        results=[]
        for translate in (False,True):
            u.reg_write(UC_ARM_REG_CPSR,0x10)
            for reg,v in zip(regs,[a,b,n]+[0]*10+[data+0x8000,stop,0x10]):
                u.reg_write(reg,v)
            pc=symbols[name]
            u.ctl_flush_tb()
            if translate:
                hook=u.hook_add(UC_HOOK_CODE,boundary,begin=base,end=data-1)
                for _ in range(1000):
                    if pc==stop: break
                    src=bytes(u.mem_read(pc,4))
                    length=lib.retry(src,4,pc,out)
                    assert length,(name,hex(pc-base),src.hex())
                    u.mem_write(stub,out.raw[:length])
                    u.ctl_flush_tb()
                    u.emu_start(stub|1,stop,count=16)
                    pc=u.reg_read(UC_ARM_REG_PC)
                u.hook_del(hook)
            else:
                u.emu_start(pc,stop,count=1000)
            assert u.reg_read(UC_ARM_REG_PC)==stop,name
            results.append([u.reg_read(r) for r in regs])
        assert results[0]==results[1],(name,results)
    print(len(calls),'SQLite call comparisons passed')


def check(path):
    print(Path(path).name)
    with open(path,'rb') as stream:
        elf=ELFFile(stream)
        assert elf['e_machine']=='EM_ARM' and elf.little_endian
        text=elf.get_section_by_name('.text')
        if elf.get_section_by_name('.symtab'):
            offsets=mapped(elf,text)
        elif hashlib.sha256(text.data()).hexdigest()==web128:
            print('  WebView 128 direct-flow sample only')
            offsets=webview(text.data(),text['sh_addr'])
        else:
            raise ValueError('Need ARM mapping symbols or the known WebView 128 image')
        missed=report(text,offsets)
        plt=elf.get_section_by_name('.plt')
        if plt:
            code=plt.data()
            missed+=report(plt,(i for i in range(0,len(code),4) if code[i:i+4]!=b'\xd4'*4))
        if elf.get_section_by_name('.dynsym').get_symbol_by_name('sqlite3_stricmp'):
            sqlite_calls(elf)
        return missed


if __name__=='__main__':
    if not sys.argv[1:]: sys.exit('Supply ARM ELF files')
    sys.exit(int(sum(check(p) for p in sys.argv[1:])!=0))
