// (wprove1, gsfail) a fuzzed name longer than the 70-byte buffer: the original's strcat overruns into its /GS cookie (the real
// __security_check_cookie ends the process), clang's into its saved ebp. Such inputs are set aside as gs_failure
// STATUS: equivalent (tools/equiv.py level 3: 16479 inputs, branch coverage 6/6)
// FUN_001ecd00 @ 0x001ecd00
// cl-flags: /GS
// equiv-map: ___security_cookie = 0x004d9968
// FUN_001ecd00: build "crush_<name>" and hand it to FUN_001ec980
#include "gen/owners.h"
extern "C" char *__cdecl strcat(char *dst, const char *src);


void owners::Crusher_1ecd00::FUN_001ecd00(const char *name, hulk_intptr a)
{
    struct Frame {
        char buf[70];
        char pad[2];
    } f = { "crush_" };
    if (name != 0) {
        strcat(f.buf, name);
        FUN_001ec980(((int)a) + 1, f.buf);   // wrong: a source bug the rule must not hide
    }
}
