// Execute actual FSQRT instructions against independent MPFR golden vectors.
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "x87_sqrt_vectors.h"

struct Raw80 { uint64_t sig; uint16_t exponent; } __attribute__((packed));
static Raw80 calculate(Raw80 in,uint16_t cw) {
    Raw80 out;
    __asm__ volatile("fldcw %2; fldt %1; fsqrt; fstpt %0" : "=m"(out) : "m"(in),"m"(cw) : "st");
    return out;
}
int main() {
    uint16_t saved;
    __asm__ volatile("fnstcw %0":"=m"(saved));
    const uint16_t pcs[]={0,0x200,0x300},rcs[]={0,0x400,0x800,0xc00};
    for(size_t i=0;i<sizeof(sqrt_vectors)/sizeof(sqrt_vectors[0]);++i) {
        const auto& v=sqrt_vectors[i];
        for(int p=0;p<3;++p)for(int r=0;r<4;++r) {
            uint16_t cw=0x7f|pcs[p]|rcs[r],after;
            Raw80 out=calculate({v.significand,v.exponent},cw);
            __asm__ volatile("fnstcw %0":"=m"(after));
            if(out.sig!=v.out_sig[p*4+r] || out.exponent!=v.out_exp[p*4+r] || after!=cw) {
                __asm__ volatile("fldcw %0"::"m"(saved));
                printf("tx87sqrt failed: vector %u cw %04x got %04x:%016llx\n",(unsigned)i,cw,out.exponent,(unsigned long long)out.sig);
                return 1;
            }
        }
    }
    const uint16_t signs[]={0,0x8000};
    for(uint16_t sign:signs) {
        Raw80 out=calculate({0,sign},0x27f);
        if(out.sig!=0 || out.exponent!=sign){__asm__ volatile("fldcw %0"::"m"(saved));return 1;}
    }
    Raw80 inf=calculate({0x8000000000000000ULL,0x7fff},0x27f);
    __asm__ volatile("fldcw %0"::"m"(saved));
    if(inf.sig!=0x8000000000000000ULL || inf.exponent!=0x7fff)return 1;
    puts("tx87sqrt completed with great success");
    return 0;
}
