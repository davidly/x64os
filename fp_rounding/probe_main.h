static void print_ext(const unsigned char *r) {
    uint64_t m; uint16_t se; memcpy(&m, r, 8); memcpy(&se, r + 8, 2);
    printf("%04x%016llx", se, (unsigned long long)m);
}

#define SSE2OP(insn) asm volatile("ldmxcsr %3; movsd %1, %%xmm0; movsd %2, %%xmm1; " insn " %%xmm1, %%xmm0; movsd %%xmm0, %0; stmxcsr %4" \
    : "=m"(rd) : "m"(*(const uint64_t *)c.a), "m"(*(const uint64_t *)c.b), "m"(mx), "m"(mxo) : "xmm0", "xmm1", "memory")
#define SSE1OP(insn) asm volatile("ldmxcsr %3; movss %1, %%xmm0; movss %2, %%xmm1; " insn " %%xmm1, %%xmm0; movss %%xmm0, %0; stmxcsr %4" \
    : "=m"(rf) : "m"(*(const uint32_t *)c.a), "m"(*(const uint32_t *)c.b), "m"(mx), "m"(mxo) : "xmm0", "xmm1", "memory")
#define X87OP(insn) asm volatile("fnclex; fldcw %2; fldt %4; fldt %3; " insn "; fnstsw %1; fstpt %0; fstp %%st(0)" \
    : "=m"(rx), "=m"(sw) : "m"(cw), "m"(*(const unsigned char (*)[10])c.a), "m"(*(const unsigned char (*)[10])c.b) : "st", "st(1)", "memory")
#define ROUND(imm) asm volatile("ldmxcsr %2; roundsd $" #imm ", %1, %%xmm0; movsd %%xmm0, %0; stmxcsr %3" \
    : "=m"(rd) : "m"(*(const uint64_t *)c.a), "m"(mx), "m"(mxo) : "xmm0", "memory")

// ROUNDSD is SSE4.1. When CPUID doesn't report SSE4.1 (x64os doesn't), the probe prints "skip" for those cases.
static bool has_sse41() {
    unsigned a = 1, b, c = 0, d;
#if defined(__i386__) && defined(__PIC__)
    asm volatile("xchg %%ebx, %1; cpuid; xchg %%ebx, %1" : "+a"(a), "=&r"(b), "+c"(c), "=d"(d));
#else
    asm volatile("cpuid" : "+a"(a), "=b"(b), "+c"(c), "=d"(d));
#endif
    return (c >> 19) & 1;
}

int main() {
    const bool sse41 = has_sse41();
    unsigned short cw0; unsigned mx0;
    asm volatile("fnstcw %0; stmxcsr %1" : "=m"(cw0), "=m"(mx0));
    for (unsigned i = 0; i < ncases; ++i) {
        const Case &c = cases[i];
        unsigned mx = 0x1f80 | c.rc << 13 | (c.env & 1 ? 0x8000 : 0) | (c.env & 2 ? 0x40 : 0), mxo = 0;
        unsigned short cw = 0x7f | c.pc << 8 | c.rc << 10, sw = 0;
        uint64_t rd = 0; uint32_t rf = 0; unsigned char rx[10] = {}; int32_t ri = 0; int64_t rl = 0;
        printf("%u ", i);
        switch (c.kind) {
        case SSE_D:
            switch (c.op) { case 0: SSE2OP("addsd"); break; case 1: SSE2OP("subsd"); break; case 2: SSE2OP("mulsd"); break;
                            case 3: SSE2OP("divsd"); break; case 4: SSE2OP("sqrtsd"); break; }
            printf("%016llx %02x\n", (unsigned long long)rd, mxo & 0x3f); break;
        case SSE_F:
            switch (c.op) { case 0: SSE1OP("addss"); break; case 1: SSE1OP("subss"); break; case 2: SSE1OP("mulss"); break;
                            case 3: SSE1OP("divss"); break; case 4: SSE1OP("sqrtss"); break; }
            printf("%08x %02x\n", rf, mxo & 0x3f); break;
        case X87:
            switch (c.op) { case 0: X87OP("fadd %%st(1), %%st"); break; case 1: X87OP("fsub %%st(1), %%st"); break;
                            case 2: X87OP("fmul %%st(1), %%st"); break; case 3: X87OP("fdiv %%st(1), %%st"); break;
                            case 4: X87OP("fsqrt"); break; }
            print_ext(rx); printf(" %03x\n", sw & 0x23f); break;
        case FST64:
            asm volatile("fldcw %2; fldt %3; fnclex; fstpl %0; fnstsw %1" : "=m"(rd), "=m"(sw) : "m"(cw), "m"(*(const unsigned char (*)[10])c.a) : "st", "memory");
            printf("%016llx %03x\n", (unsigned long long)rd, sw & 0x23f); break;
        case FST32:
            asm volatile("fldcw %2; fldt %3; fnclex; fstps %0; fnstsw %1" : "=m"(rf), "=m"(sw) : "m"(cw), "m"(*(const unsigned char (*)[10])c.a) : "st", "memory");
            printf("%08x %03x\n", rf, sw & 0x23f); break;
        case FIST32:
            asm volatile("fldcw %2; fldt %3; fnclex; fistpl %0; fnstsw %1" : "=m"(ri), "=m"(sw) : "m"(cw), "m"(*(const unsigned char (*)[10])c.a) : "st", "memory");
            printf("%08x %03x\n", (uint32_t)ri, sw & 0x23f); break;
        case FIST64:
            asm volatile("fldcw %2; fldt %3; fnclex; fistpll %0; fnstsw %1" : "=m"(rl), "=m"(sw) : "m"(cw), "m"(*(const unsigned char (*)[10])c.a) : "st", "memory");
            printf("%016llx %03x\n", (unsigned long long)rl, sw & 0x23f); break;
        case FISTT32:
            asm volatile("fldcw %2; fldt %3; fnclex; fisttpl %0; fnstsw %1" : "=m"(ri), "=m"(sw) : "m"(cw), "m"(*(const unsigned char (*)[10])c.a) : "st", "memory");
            printf("%08x %03x\n", (uint32_t)ri, sw & 0x23f); break;
        case FRNDINT:
            asm volatile("fldcw %2; fldt %3; fnclex; frndint; fnstsw %1; fstpt %0" : "=m"(rx), "=m"(sw) : "m"(cw), "m"(*(const unsigned char (*)[10])c.a) : "st", "memory");
            print_ext(rx); printf(" %03x\n", sw & 0x23f); break;
        case CVTSD2SI:
            asm volatile("ldmxcsr %2; cvtsd2si %1, %0; stmxcsr %3" : "=r"(ri) : "m"(*(const uint64_t *)c.a), "m"(mx), "m"(mxo) : "memory");
            printf("%08x %02x\n", (uint32_t)ri, mxo & 0x3f); break;
        case CVTTSD2SI:
            asm volatile("ldmxcsr %2; cvttsd2si %1, %0; stmxcsr %3" : "=r"(ri) : "m"(*(const uint64_t *)c.a), "m"(mx), "m"(mxo) : "memory");
            printf("%08x %02x\n", (uint32_t)ri, mxo & 0x3f); break;
        case CVTSS2SI:
            asm volatile("ldmxcsr %2; cvtss2si %1, %0; stmxcsr %3" : "=r"(ri) : "m"(*(const uint32_t *)c.a), "m"(mx), "m"(mxo) : "memory");
            printf("%08x %02x\n", (uint32_t)ri, mxo & 0x3f); break;
        case CVTSD2SI64:
#ifdef __x86_64__
            asm volatile("ldmxcsr %2; cvtsd2si %1, %0; stmxcsr %3" : "=r"(rl) : "m"(*(const uint64_t *)c.a), "m"(mx), "m"(mxo) : "memory");
            printf("%016llx %02x\n", (unsigned long long)rl, mxo & 0x3f);
#else
            printf("n/a\n");
#endif
            break;
        case CVTSD2SS:
            asm volatile("ldmxcsr %2; cvtsd2ss %1, %%xmm0; movss %%xmm0, %0; stmxcsr %3" : "=m"(rf) : "m"(*(const uint64_t *)c.a), "m"(mx), "m"(mxo) : "xmm0", "memory");
            printf("%08x %02x\n", rf, mxo & 0x3f); break;
        case ROUNDSD:
            if (!sse41) { puts("skip"); break; }
            switch (c.op) { case 0: ROUND(0); break; case 1: ROUND(1); break; case 2: ROUND(2); break; case 3: ROUND(3); break;
                            case 4: ROUND(4); break; case 8: ROUND(8); break; case 12: ROUND(12); break; }
            printf("%016llx %02x\n", (unsigned long long)rd, mxo & 0x3f); break;
        }
        asm volatile("fnclex; fldcw %0; ldmxcsr %1" : : "m"(cw0), "m"(mx0));
    }
}
