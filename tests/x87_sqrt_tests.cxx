#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <stdexcept>
#include <vector>
#include "x87.hxx"
#ifdef X87_SQRT_MPFR
#define MPFR_USE_INTMAX_T
#include <mpfr.h>
#endif

using x87::ext80;
static unsigned checks;
static ext80 raw(uint16_t exp, uint64_t sig, bool sign=false) {
    ext80 x; x.exp=exp; x.sig=sig; x.sign=sign; return x;
}
static void equal(const ext80& in, uint16_t cw, const ext80& expected) {
    ext80::set_control_word(cw);
    ext80 got=ext80::sqrt(in); ++checks;
    if (got.exp!=expected.exp || got.sig!=expected.sig || got.sign!=expected.sign || ext80::get_control_word()!=cw) {
        std::fprintf(stderr,"sqrt cw=%04x input=%d:%04x:%016llx expected=%d:%04x:%016llx actual=%d:%04x:%016llx\n",
            cw,in.sign,in.exp,(unsigned long long)in.sig,expected.sign,expected.exp,(unsigned long long)expected.sig,
            got.sign,got.exp,(unsigned long long)got.sig);
        throw std::runtime_error("incorrect x87 sqrt");
    }
}
static void vectors() {
    const uint16_t pcs[]={0,0x200,0x300};
    const uint16_t rcs[]={0,0x400,0x800,0xc00};
    const uint64_t lower[]={0xb504f30000000000ull,0xb504f333f9de6000ull,0xb504f333f9de6484ull};
    const uint64_t upper[]={0xb504f40000000000ull,0xb504f333f9de6800ull,0xb504f333f9de6485ull};
    for (int p=0;p<3;++p) for (uint16_t rc:rcs) {
        uint16_t cw=0x7f|pcs[p]|rc;
        uint64_t sig=rc==0x800 ? upper[p] : rc==0 && p==1 ? upper[p] : lower[p];
        equal(raw(0x4000,ext80::SIG_INT_BIT),cw,raw(0x3fff,sig));
        equal(ext80::make_zero(),cw,ext80::make_zero());
        equal(ext80::make_zero(true),cw,ext80::make_zero(true));
        equal(ext80::make_inf(),cw,ext80::make_inf());
        equal(raw(0x3fff,ext80::SIG_INT_BIT),cw,raw(0x3fff,ext80::SIG_INT_BIT));
        equal(raw(0x4001,ext80::SIG_INT_BIT),cw,raw(0x4000,ext80::SIG_INT_BIT));
        for (ext80 x:{raw(0x3fff,ext80::SIG_INT_BIT,true),ext80::make_inf(true),raw(0x7fff,0xc000000000001234ull,true),raw(0x7fff,0x8000000000001234ull)}) {
            ext80::set_control_word(cw);auto y=ext80::sqrt(x);++checks;
            if(!y.is_nan() || !(y.sig&ext80::QNAN_BIT) || ext80::get_control_word()!=cw)
                throw std::runtime_error("sqrt special-value handling or control-word mutation");
        }
    }
}

#ifdef X87_SQRT_MPFR
static uint64_t state=0x54ef129ac031b76dull;
static uint64_t random64() {state^=state<<13;state^=state>>7;state^=state<<17;return state;}
static void set_exact(mpfr_t x,const ext80& v) {
    mpfr_set_uj(x,v.sig,MPFR_RNDN);
    mpfr_mul_2si(x,x,(v.exp ? int(v.exp):1)-ext80::EXP_BIAS-63,MPFR_RNDN);
}
static ext80 from_mpfr(mpfr_t x) {
    mpfr_t scaled;mpfr_init2(scaled,256);
    mpfr_exp_t e=mpfr_get_exp(x);
    mpfr_mul_2si(scaled,x,64-e,MPFR_RNDN);
    uint64_t sig=(uint64_t)mpfr_get_uj(scaled,MPFR_RNDZ);
    mpfr_clear(scaled);
    return raw((uint16_t)(e-1+ext80::EXP_BIAS),sig);
}
static ext80 neighbor(ext80 v,bool up) {
    if(up) {if(v.sig==UINT64_MAX){v.sig=ext80::SIG_INT_BIT;++v.exp;}else ++v.sig;}
    else {if(v.sig==ext80::SIG_INT_BIT){v.sig=UINT64_MAX;--v.exp;}else --v.sig;}
    return v;
}
static void oracle() {
    std::vector<ext80> samples;
    const uint16_t exps[]={1,2,0x3ffe,0x3fff,0x4000,0x4001,0x7ffd,0x7ffe};
    const uint64_t sigs[]={0x8000000000000000ull,0x8000000000000001ull,0x80000000000003ffull,0x8000000000000400ull,0x8000000000000401ull,0xb504f333f9de6484ull,0xfffffffffffffffeull,0xffffffffffffffffull};
    for(auto e:exps)for(auto sig:sigs)samples.push_back(raw(e,sig));
    for(uint64_t sig:{1ull,2ull,3ull,0x00000000000007ffull,0x0000000000000800ull,0x0000000000000801ull,0x3fffffffffffffffull,0x7fffffffffffffffull})samples.push_back(raw(0,sig));
    for(int n=0;n<5000;++n) {
        uint16_t e=(uint16_t)(random64()%0x7fff);
        uint64_t sig=random64();
        if(e)sig|=ext80::SIG_INT_BIT;else{sig&=ext80::SIG_FRAC_MASK;if(!sig)sig=1;}
        samples.push_back(raw(e,sig));
    }
    mpfr_t input,result,root,square,rounded;
    mpfr_inits2(256,input,result,root,square,rounded,(mpfr_ptr)0);
    // Inputs surrounding squares of target-precision halfway values detect
    // double rounding that simply refining at 64 bits would still permit.
    for(int P:{24,53})for(int n=0;n<512;++n) {
        int drop=64-P;uint64_t mask=(1ull<<drop)-1;
        uint64_t sig=(random64()|ext80::SIG_INT_BIT)&~mask;
        sig|=1ull<<(drop-1);
        set_exact(root,raw(0x3fff,sig));
        mpfr_sqr(square,root,MPFR_RNDN);
        mpfr_set_prec(rounded,64);mpfr_set(rounded,square,MPFR_RNDN);
        ext80 center=from_mpfr(rounded);
        samples.push_back(neighbor(center,false));samples.push_back(center);samples.push_back(neighbor(center,true));
    }
    const uint16_t pcs[]={0,0x200,0x300};const int precisions[]={24,53,64};
    const uint16_t rcs[]={0,0x400,0x800,0xc00};
    const mpfr_rnd_t rounds[]={MPFR_RNDN,MPFR_RNDD,MPFR_RNDU,MPFR_RNDZ};
    for(const auto& sample:samples) {
        set_exact(input,sample);
        for(int p=0;p<3;++p)for(int r=0;r<4;++r) {
            mpfr_set_prec(result,precisions[p]);mpfr_sqrt(result,input,rounds[r]);
            equal(sample,0x7f|pcs[p]|rcs[r],from_mpfr(result));
        }
    }
    mpfr_clears(input,result,root,square,rounded,(mpfr_ptr)0);
    std::printf("MPFR oracle: %zu inputs, 3 precisions, 4 rounding modes\n",samples.size());
}
#endif
int main() {
    try {
        vectors();
#ifdef X87_SQRT_MPFR
        oracle();
#endif
        std::printf("x87 sqrt: %u checks passed\n",checks);
    }catch(const std::exception& e){std::fprintf(stderr,"%s\n",e.what());return 1;}
    return 0;
}
