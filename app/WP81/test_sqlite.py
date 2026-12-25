"""Reproduce Mihon 0.21.3's WP8.1 ARM fault and check the SQLite barrier fix."""
import hashlib
import io
from pathlib import Path
import subprocess
import sys
import tempfile
import zipfile

from elftools.elf.elffile import ELFFile
from unicorn import (Uc, UcError, UC_ARCH_ARM, UC_MODE_ARM, UC_HOOK_MEM_WRITE_UNMAPPED,
                     UC_ERR_WRITE_UNMAPPED)
from unicorn.arm_const import (UC_ARM_REG_SP, UC_ARM_REG_LR, UC_ARM_REG_R0,
                              UC_ARM_REG_R1, UC_ARM_REG_R3, UC_ARM_REG_PC)

BASE = 0x7b850000
INIT = BASE + 0x27da8
RETURN = BASE + 0x27e8c
STOP = 0x43000000


def patch(code):
    # Compile the exact loader helper independently of the Phone SDK.
    wrapper = """
#include "mg_wp81_barrier.h"
#include <stdio.h>
#include <assert.h>
static u8 data[1024 * 1024];
int main(void) {
    size_t n = fread(data, 1, sizeof(data), stdin);
    assert(n < sizeof(data));
    assert(!mg_wp81_barrier(data, 8));
    assert(mg_wp81_barrier(data, n));
    assert(!mg_wp81_barrier(data, n));
    return fwrite(data, 1, n, stdout) != n;
}
"""
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / 'barrier'
        arm = Path(__file__).resolve().parents[2] / 'core/src/arm'
        subprocess.run(['cc', '-std=c11', '-I', arm, '-x', 'c', '-', '-o', exe],
                       input=wrapper.encode(), check=True)
        result = subprocess.check_output([exe], input=code)
    before = bytes.fromhex('00309fe5 13ff2fe1 a00fffff')
    after = bytes.fromhex('5ff07ff5 1eff2fe1 a00fffff')
    assert code.count(before) == 1 and result == code.replace(before, after)
    return result


def image(elf, patched):
    emu = Uc(UC_ARCH_ARM, UC_MODE_ARM)
    emu.mem_map(BASE, 0x120000)
    for seg in elf.iter_segments():
        if seg['p_type'] == 'PT_LOAD':
            code = seg.data()
            if patched and seg['p_flags'] & 1:
                code = patch(code)
            emu.mem_write(BASE + seg['p_vaddr'], code)
    emu.mem_map(0x08ae0000, 0x10000)
    emu.reg_write(UC_ARM_REG_SP, 0x08aef460)
    emu.reg_write(UC_ARM_REG_LR, STOP)
    return emu


def check_mihon(apk):
    with zipfile.ZipFile(apk) as z:
        data = z.read('lib/armeabi-v7a/libsqliteJni.so')
    if hashlib.sha256(data).hexdigest() != '15ae0d5bd3021f183089f6d8ffc8dea091e6597d6e6ee4fa058a12e1ff36227f':
        raise ValueError('Expected the ARM32 SQLite library from Mihon v0.21.3')
    elf = ELFFile(io.BytesIO(data))
    emu = image(elf, False)
    emu.emu_start(INIT, 0xffff0fa0, count=200)
    assert emu.reg_read(UC_ARM_REG_PC) == emu.reg_read(UC_ARM_REG_R3) == 0xffff0fa0
    assert emu.reg_read(UC_ARM_REG_LR) == RETURN
    assert emu.reg_read(UC_ARM_REG_R1) == 0x7b88ba94

    writes = []
    emu.hook_add(UC_HOOK_MEM_WRITE_UNMAPPED, lambda u, t, a, n, v, d: writes.append(a))
    try:
        emu.emu_start(RETURN | 1, STOP, count=1)  # Simulate WP8.1 resuming in Thumb state.
    except UcError as exc:
        if exc.errno != UC_ERR_WRITE_UNMAPPED:
            raise
    assert writes == [0xf7117528]

    emu = image(elf, True)
    emu.emu_start(INIT, STOP, count=200)
    assert emu.reg_read(UC_ARM_REG_PC) == STOP and emu.reg_read(UC_ARM_REG_R0) == 0
    assert int.from_bytes(emu.mem_read(0x7b95e568, 4), 'little') == 0x7b88b990
    print('Reproduced write to 0xf7117528. Patched sqlite3MutexInit returned SQLITE_OK.')


if __name__ == '__main__':
    check_mihon(sys.argv[1])
