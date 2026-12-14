// Reads "se significand" hex pairs (80-bit extended operands) from stdin, one per line, and prints the raw results of
// x87 FSIN, FCOS and FPTAN for each as "se significand" pairs. Builds as C or C++ with GCC or Clang on any x86 host.
#include <stdio.h>
#include <stdint.h>

struct x80 { uint64_t sig; uint16_t se; } __attribute__( ( packed ) );

#define CLOBBERS "st", "st(1)", "st(2)", "st(3)", "st(4)", "st(5)", "st(6)", "st(7)", "memory"

int main( void )
{
    unsigned se;
    unsigned long long sig;
    while ( 2 == scanf( "%x %llx", &se, &sig ) )
    {
        struct x80 in, s, c, t;
        in.sig = sig;
        in.se = (uint16_t) se;
        __asm__ volatile( "fninit\n fldt %3\n fsin\n fstpt %0\n"
                          " fldt %3\n fcos\n fstpt %1\n"
                          " fldt %3\n fptan\n fstp %%st(0)\n fstpt %2\n fninit"
                          : "=m"( s ), "=m"( c ), "=m"( t ) : "m"( in ) : CLOBBERS );
        printf( "%04x %016llx %04x %016llx %04x %016llx\n", s.se, (unsigned long long) s.sig, c.se,
                (unsigned long long) c.sig, t.se, (unsigned long long) t.sig );
    }
    return 0;
}
