#include "../../core/src/dvm/mg_dvm_string_ops.h"
#include <assert.h>
#include <stdio.h>

int main(void)
{
    const uint16_t text[] = {'a', 0xd83d, 0xde00, 0, 'a', 0xd83d, 0xdbff, 0xdfff};
    assert(dvm_index_of(text, 8, 0x1f600, -1) == 1);
    assert(dvm_index_of(text, 8, 0x1f600, 2) == -1);
    assert(dvm_index_of(text, 8, 0x10ffff, 0) == 6);
    assert(dvm_index_of(text, 8, 0x110000, 0) == -1);
    assert(dvm_index_of(text, 8, -1, 0) == -1);
    assert(dvm_index_of(text, 8, 0, INT32_MIN) == 3);
    assert(dvm_index_of(text, 8, 'a', 1) == 4);
    assert(dvm_index_of(text, 8, 0xde00, 2) == 2);
    assert(dvm_index_of(text, 8, 0xd83d, 2) == 5);
    assert(dvm_index_of(text, 8, 0x1f600, INT32_MAX) == -1);
    assert(dvm_matches_at(text, 8, text, 2, 4));
    assert(!dvm_matches_at(text, 8, text, 3, 4));
    assert(dvm_matches_at(text, 8, text + 6, 2, 6));
    assert(!dvm_matches_at(text, 8, text, 2, 7));
    assert(dvm_matches_at(text, 8, text, 0, 8));
    assert(!dvm_matches_at(text, 8, text, 0, -1));
    assert(!dvm_matches_at(text, 8, text, 0, INT32_MAX));
    assert(dvm_find_text(text, 8, text, 3, -9) == 0);
    assert(dvm_find_text(text, 8, text, 2, 1) == 4);
    assert(dvm_find_text(text, 8, text+6, 1, 3) == 6);
    assert(dvm_find_text(text, 8, text, 0, INT32_MAX) == 8);
    assert(dvm_find_text(text, 8, text, 3, INT32_MAX) == -1);
    assert(dvm_find_text(text, 2, text, 3, 0) == -1);
    puts("Java string search and prefix/suffix boundary cases passed");
}
