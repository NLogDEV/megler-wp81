"""Execute the phone fault path with a full shared cache and changing WebView code.

Pass an ARM APPX and its matching linker map. Requires pefile and Unicorn.
Model host page APIs, locks and guest mapping membership. The translator and its Thumb output run
from the executable and the protected pages it fills.
"""
from pathlib import Path
from zipfile import ZipFile
import struct
import sys
import pefile
from unicorn import Uc, UC_ARCH_ARM, UC_MODE_ARM, UC_HOOK_CODE
from unicorn.arm_const import (UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_PC,
    UC_ARM_REG_LR, UC_ARM_REG_SP, UC_ARM_REG_CPSR, UC_ARM_REG_C1_C0_2, UC_ARM_REG_FPEXC, UC_ARM_REG_D0)

with ZipFile(sys.argv[1]) as z:
    pe = pefile.PE(data=z.read('Megler.exe'))
sym = {}
for line in Path(sys.argv[2]).read_text(errors='replace').splitlines():
    fields = line.split()
    if len(fields) >= 3 and fields[1] in (
            'mg_wp81_translate_fault', 'mg_wp81_resume_arm', 'mg_wp81_retry_release',
            'mg_mem_page_state', 'mg_mem_reserve', 'mg_mem_commit', 'mg_mem_protect',
            'mg_mem_decommit', 'mg_mem_release', 'mg_icache_flush',
            'on_fault', 'mg_ld_text_fault', 'mg_mmap_live_page', 'mg_lock_acquire', 'mg_lock_release',
            'retry_used', 'retry_pages', 'retry_pc', 'g_code', 'branch_bank'):
        sym[fields[1]] = int(fields[2], 16)

u = Uc(UC_ARCH_ARM, UC_MODE_ARM)
image = pe.get_memory_mapped_image()
base = pe.OPTIONAL_HEADER.ImageBase
u.mem_map(base, (len(image)+4095) & ~4095)
u.mem_write(base, image)
u.reg_write(UC_ARM_REG_C1_C0_2, 0xf00000)
u.reg_write(UC_ARM_REG_FPEXC, 0x40000000)
stop, state, flags, sp = 0x10000000, 0x10001000, 0x10002000, 0x1000f000
u.mem_map(stop, 65536)
def words(addr, *v):
    u.mem_write(addr, struct.pack('<%dI'%len(v), *v))

for teb in (0x12000000, 0x12010000):
    u.mem_map(teb, 65536)
    words(teb+0x2c, teb+0x100)
    words(teb+0x100, teb+0x200)
u.cpr_write(15, 0, 13, 0, 2, 0, False, 0x12000000)

def call(name, *args):
    u.reg_write(UC_ARM_REG_CPSR, 0x10)
    u.reg_write(UC_ARM_REG_SP, sp)
    u.reg_write(UC_ARM_REG_LR, stop|1)
    for i, val in enumerate(args):
        u.reg_write(UC_ARM_REG_R0+i, val)
    u.emu_start(sym[name]|1, stop, count=300000)
    assert u.reg_read(UC_ARM_REG_PC)==stop and u.reg_read(UC_ARM_REG_SP)==sp
    return u.reg_read(UC_ARM_REG_R0)

regions = {}
page_rights = {}
prot = 5
protection = {}
demand = {}
deny = None
def host(cpu, address, size, name):
    a,b,c = [cpu.reg_read(r) for r in (UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2)]
    result = 1
    if name == deny:
        result = 0
    elif name in ('mg_lock_acquire','mg_lock_release'):
        pass
    elif name == 'mg_mmap_live_page':
        result = int(a==pc)
    elif name == 'mg_ld_text_fault':
        assert not b and not c
        result = int(a in demand)
        if result:
            protection[a] = demand.pop(a)
    elif name == 'mg_mem_page_state':
        cpu.mem_write(b, b'\1')
        words(c, protection.get(a & ~4095, prot))
    elif name == 'mg_mem_reserve':
        result = 0x30000000+len(regions)*0x10000
        assert 0 < a <= 65536
        cpu.mem_map(result, a, 0)
        regions[result] = a
    elif name == 'mg_mem_release':
        assert regions.pop(a)==b
        cpu.mem_unmap(a, b)
    elif name == 'mg_icache_flush':
        assert page_rights[a]==5
        cpu.ctl_remove_cache(a,a+b)
    else:
        assert a%4096==0 and b%4096==0
        rights = 0 if name=='mg_mem_decommit' else c
        assert rights in (0, 3, 5)
        if 0x20000000<=a<0x21000000 and a not in page_rights:
            assert name=='mg_mem_commit'
            cpu.mem_map(a,b,rights)
        else:
            cpu.mem_protect(a,b,rights)
        for at in range(a,a+b,4096):
            page_rights[at] = rights
    cpu.reg_write(UC_ARM_REG_R0, result)
    cpu.reg_write(UC_ARM_REG_PC, cpu.reg_read(UC_ARM_REG_LR))

for name in sym:
    if name.startswith(('mg_mem_', 'mg_lock_')) or name in ('mg_icache_flush','mg_mmap_live_page','mg_ld_text_fault'):
        u.hook_add(UC_HOOK_CODE,host,name,begin=sym[name],end=sym[name])

# Simulate .28 after all 2048 shared pages have been committed. There
# is an empty hash bucket, but the allocator may not grow the cache.
words(sym['retry_pages'],0x20000000)
words(sym['retry_used'],2048)
pc = 0x74bd07a0
u.mem_map(pc & ~4095,4096)
u.mem_write(pc-8,bytes.fromhex('078085e5 c5ffffea bf0e1ae5 0230a0e3 a44b0fe3'))
via = [0x7af0007d,0x7af00f0d,0x6f,0x7518896d,6,6,6,0,0x7af007d9,0x847,0x7b598fff,
       0x0b75e730,0x7af0007d,0x0b75e6b8,0x74bcf7c0]
u.mem_map(via[10] & ~4095,4096)
registers = [UC_ARM_REG_R0+i for i in range(13)] + [UC_ARM_REG_SP,UC_ARM_REG_LR]
def translate(at):
    words(state,*via,at)
    words(flags,0x60000010)
    return call('mg_wp81_translate_fault',at,state,flags,flags+4)

def run(at,slot,dest,value):
    assert slot&1 and page_rights[slot&~4095]==5, hex(slot)
    for reg,val in zip(registers,struct.unpack('<15I',u.mem_read(state,60))):
        u.reg_write(reg,val)
    u.reg_write(UC_ARM_REG_CPSR,struct.unpack('<I',u.mem_read(flags,4))[0])
    u.emu_start(slot,at+4,count=16)
    expected=via.copy()
    expected[dest]=value
    assert u.reg_read(UC_ARM_REG_PC)==at+4
    assert u.reg_read(UC_ARM_REG_CPSR)==0x60000010
    assert [u.reg_read(r) for r in registers]==expected

slot = translate(pc)
assert slot, 'Via LDR rejected when the shared cache is full'
for value in (0,0x11223344,0x7af0007d,0xffffffff):
    words(via[10]-0xebf,value)
    run(pc,slot,0,value)
    assert translate(pc)==slot
print('Via .28 guest LDR replay passed with a full shared cache')

def read32(addr):
    return struct.unpack('<I',u.mem_read(addr,4))[0]

def reason():
    return bytes(u.mem_read(read32(flags+4),64)).split(b'\0')[0].decode('ascii')

def switch(teb):
    u.cpr_write(15, 0, 13, 0, 2, 0, False, teb)

# Replay the Windows fault through on_fault, including the guest mapping
# gate, selection of the translation and the exception return state.
def fault():
    words(state,*via,pc)
    words(flags,0x60000010)
    words(flags+32,1,0xc000001d,0,0,state,flags)
    assert call('on_fault',flags+32)==1
    assert read32(flags)==0x60000030 and read32(state+60)&1
    return read32(state+60)

assert fault()==slot
run(pc,slot,0,0xffffffff)
print('Via fault dispatch, Thumb exception return and guest ARM continuation passed')

# Run a second thread *before* the first returns from its fault. The first
# translation must still work when the other thread recycles all its slots.
switch(0x12010000)
second = translate(pc)
assert second and second!=slot
used=set()
for i in range(64):
    at = (pc & ~4095) + (i%16)*256 + 252
    dest = 1+i%9
    words(at,0xe51a0ebf|(dest<<12))
    words(via[10]-0xebf,0x12300000+i)
    fresh = translate(at)
    run(at,fresh,dest,0x12300000+i)
    used.add(fresh & ~4095)
assert len(used)==8 and len(regions)==2
switch(0x12000000)
words(pc,0xe51a0ebf)
run(pc,slot,0,0x1230003f)
for i in range(32):
    dest = i%10
    words(pc,0xe51a0ebf|(dest<<12))
    run(pc,translate(pc),dest,0x1230003f)
assert read32(sym['retry_used'])==2048
print('Two independent threads, 64 span replacements and 32 JIT edits passed')

# Reuse an instruction whose literal changes on the next page. Empty the
# guest page after testing to check that no speculation overreads it.
edge = (pc|4095)-3
u.mem_map(edge+4,4096)
words(edge,0xed9f0b01)  # vldr d0,[pc,#4]
for value in (0x12345678,0x9abcdef0):
    words(edge+12,value,0x40404040)
    thumb = translate(edge)
    assert thumb&1 and read32((thumb&~1)+12)==value
u.mem_unmap(edge+4,4096)
words(edge,0xe51a0ebf)
# Stop at the instruction after the translated load, before fetching the
# next guest instruction.
run(edge,translate(edge),0,0x1230003f)
for prot,op,error in [(3,0xe51a0ebf,'non-executable'),(5,0xe7f000f0,'unsupported')]:
    words(pc,op)
    assert translate(pc)==0 and error in reason()
    assert u.mem_read(state,64)==struct.pack('<16I',*via,pc) and read32(flags)==0x60000010
print('Cross-page literal refresh, last word, RW page and undefined opcode checks passed')

# Simulate no room in either common continuation bank. The two threads
# must be able to have different pending ARM destinations simultaneously.
g_code=0x13000000
u.mem_map(g_code,65536)
words(sym['g_code'],g_code)
bank=0x13010000
u.mem_map(bank,65536)
words(sym['branch_bank'],bank)
for off in range(4096,65536,8192):
    u.mem_write(bank+off,b'\xff'*4096)
u.mem_write(g_code+61440,b'\xff'*4096)
def resume(at):
    result=call('mg_wp81_resume_arm',at)
    assert result&1 and page_rights[result&~4095]==5
    return result

def jump(thumb,at):
    u.reg_write(UC_ARM_REG_CPSR,0x60000010)
    u.emu_start(thumb,at,count=2)
    assert u.reg_read(UC_ARM_REG_PC)==at and u.reg_read(UC_ARM_REG_CPSR)==0x60000010

first=resume(pc)
switch(0x12010000)
other=resume(pc+4)
assert first!=other
jump(other,pc+4)
for i in range(12):
    at=pc+4*i
    assert resume(at)==other
    jump(other,at)
call('mg_wp81_retry_release')
switch(0x12000000)
jump(first,pc)
call('mg_wp81_retry_release')
assert not regions
print('Exhausted ARM return slots, thread isolation and cleanup passed')

# Start with an empty shared table. Simulate OS failures at each step.
# No failed publisher can leave a busy marker or spend the page budget.
words(pc,0xe51a0ebf)
for deny,expected in [('mg_mem_reserve','space'),('mg_mem_commit','commit'),('mg_mem_protect','executable')]:
    budget=2048 if deny=='mg_mem_reserve' else 0
    words(sym['retry_used'],budget)
    assert translate(pc)==0 and expected in reason()
    assert read32(sym['retry_used'])==budget and not any(u.mem_read(sym['retry_pc'],16384))
    call('mg_wp81_retry_release')
deny=None
assert not regions
# With no new commits available, a single already committed page still
# suffices to run a different span.
words(sym['retry_used'],2048)
existing=translate(pc)
deny='mg_mem_commit'
words(pc+256,0xe51a2ebf)
reused=translate(pc+256)
assert reused==existing
run(pc+256,reused,2,0x1230003f)
deny=None
call('mg_wp81_retry_release')
words(sym['retry_used'],0)
print('Recycled an existing private page under memory pressure')
shared=translate(pc)
assert 0x20000000<shared<0x21000000 and read32(sym['retry_used'])==1
run(pc,shared,0,0x1230003f)
words(pc,0xe51a1ebf)
changed=translate(pc)
assert changed!=shared and read32(sym['retry_used'])==1
run(pc,changed,1,0x1230003f)
words(pc,0xe51a0ebf)
assert translate(pc)==shared
run(pc,shared,0,0x1230003f)
call('mg_wp81_retry_release')
assert not regions
print('Failed reservation, commit and RX rollback, immutable shared code and recovery passed')

# Now reach the limit by filling the actual shared cache one span at a time.
# Interleave distinct instructions in the overflow and recheck a shared hit.
start=0x40000000
u.mem_map(start,0x100000)
u.mem_write(start,struct.pack('<I',0xe51a0ebf)*(0x100000//4))
for i in range(2304):
    at=start+256*i
    dest=i%10
    words(at,0xe51a0ebf|(dest<<12))
    words(via[10]-0xebf,0x60000000+i)
    run(at,translate(at),dest,0x60000000+i)
assert read32(sym['retry_used'])==2048 and len(regions)==1
assert fault()==shared
run(pc,shared,0,0x60000000+2303)
words(pc,0xe51a1ebf)
run(pc,fault(),1,0x60000000+2303)
call('mg_wp81_retry_release')
assert not regions
print('2304 loads across the shared cache limit, then shared hit and JIT replacement passed')

# WebP loads d20 from PC+8-368. Put the pool on the preceding page.
# Check for stale data and revoked access even after a cache hit.
pc = 0x75fa7080
pool = (pc & ~4095) - 4096
u.mem_map(pool+4096,4096)
u.mem_write(pc-8,bytes.fromhex('70ab40ee 2429f0f3 5c4b5fed 8639f2f3 107b40ee'))
prot = 5
protection[pool] = 0
assert not translate(pc) and reason()=='unreadable literal'
u.mem_map(pool,4096)
demand[pool] = 1  # first read brings a read-only page into use
for value in (0x0123456789abcdef, 0x4020ff0000000010):
    u.mem_write(pc-360,struct.pack('<Q',value))
    thumb = fault()
    u.reg_write(UC_ARM_REG_CPSR,0x20000010)
    u.reg_write(UC_ARM_REG_D0+20,0)
    u.reg_write(UC_ARM_REG_D0+4,9)
    u.emu_start(thumb,pc+4,count=8)
    assert u.reg_read(UC_ARM_REG_PC)==pc+4
    assert u.reg_read(UC_ARM_REG_D0+20)==value and u.reg_read(UC_ARM_REG_D0+4)==9
    assert u.reg_read(UC_ARM_REG_CPSR)==0x20000010
    assert translate(pc)==thumb
assert not demand and protection[pool] == 1
protection[pool] = 0
demand[pool] = 0  # loader returned, but the page is still inaccessible
assert not translate(pc) and reason()=='unreadable literal'
assert not demand
u.mem_unmap(pool,4096)
assert not translate(pc) and reason()=='unreadable literal'
assert translate(pc+4) and translate(pc+8)
print('ARM WebP d20 load, updated constants, page protection and following instructions passed')
