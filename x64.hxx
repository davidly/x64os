#pragma once

#include <inttypes.h>
#include <f80_double.h> // needed for x87 support built on on both hardware and software

struct x64;

extern void emulator_invoke_svc( x64 & cpu );                                                // called when the syscall instruction is executed
extern const char * emulator_symbol_lookup( uint64_t address, uint64_t & offset );           // returns the best guess for a symbol name and offset for the address
extern const char * emulator_symbol_lookup( uint32_t address, uint32_t & offset );           // returns the best guess for a symbol name and offset for the address
extern void emulator_hard_termination( x64 & cpu, const char *pcerr, uint64_t error_value ); // show an error and exit

template <typename T> inline bool highest_bit( T x )
{
    using U = typename std::make_unsigned<T>::type;
    static constexpr U mask = U( 1 ) << ( (sizeof( T ) * 8) - 1 );
    return ( 0 != (static_cast<U>( x ) & mask) );
} //highest_bit

template <typename T> inline bool second_highest_bit( T x )
{
    uint64_t mask = ( 0x40ull << ( ( sizeof( T ) - 1 ) * 8 ) );
    return ( 0 != ( x & (T) mask ) );
} //second_highest_bit

template <typename T> inline T mk_signed( T x )
{
    T hibit = ( ( (T) 0x80 ) << ( ( (uint8_t) sizeof( T ) - 1 ) * 8 ) );
    return ( x | hibit );
} //mk_signed

typedef struct vec16_t // 16-byte vector
{
    #ifdef TARGET_BIG_ENDIAN
        uint16_t get16( uint64_t elem ) { return flip_endian16( ui16[ elem ] ); }
        void set16( uint64_t elem, uint16_t val ) { ui16[ elem ] = flip_endian16( val ); }
        uint32_t get32( uint64_t elem ) { return flip_endian32( ui32[ elem ] ); }
        void set32( uint64_t elem, uint32_t val ) { ui32[ elem ] = flip_endian32( val ); }
        uint64_t get64( uint64_t elem ) { return flip_endian64( ui64[ elem ] ); }
        void set64( uint64_t elem, uint64_t val ) { ui64[ elem ] = flip_endian64( val ); }
        float getf( uint64_t elem ) { uint32_t x = get32( elem ); return * (float *) & x; }
        void setf( uint64_t elem, float val ) { set32( elem, * (uint32_t *) & val); }
        double getd( uint64_t elem ) { uint64_t x = get64( elem ); return * (double *) & x; }
        void setd( uint64_t elem, double val ) { set64( elem, * (uint64_t *) & val); }
    #else
        uint16_t get16( uint64_t elem ) { return ui16[ elem ];  }
        void set16( uint64_t elem, uint16_t val ) { ui16[ elem ] = val; }
        uint32_t get32( uint64_t elem ) { return ui32[ elem ];  }
        void set32( uint64_t elem, uint32_t val ) { ui32[ elem ] = val; }
        uint64_t get64( uint64_t elem ) { return ui64[ elem ];  }
        void set64( uint64_t elem, uint64_t val ) { ui64[ elem ] = val; }
        float getf( uint64_t elem ) { return f[ elem ]; }
        void setf( uint64_t elem, float val ) { f[ elem ] = val; }
        double getd( uint64_t elem ) { return d[ elem ]; }
        void setd( uint64_t elem, double val ) { d[ elem ] = val; }
    #endif

    uint8_t get8( uint64_t elem ) { return ui8[ elem ]; }
    void set8( uint64_t elem, uint8_t val ) { ui8[ elem ] = val; }

    vec16_t() { zero(); }
    void zero() { ui64[ 0 ] = 0; ui64[ 1 ] = 0; }

    private: // private to force use of the endian-safe member functions
        union
        {
            uint64_t ui64[ 2 ];
            uint32_t ui32[ 4 ];
            uint16_t ui16[ 8 ];
            uint8_t ui8[ 16 ];
            double d[ 2 ];
            float f[ 4 ];
        };
} vec16_t;

typedef struct reg8_t // 8-byte register
{
    union
    {
        uint64_t q;
        #ifdef TARGET_BIG_ENDIAN
            struct { uint32_t filler_d; uint32_t d; };
            struct { uint32_t filler_w1; uint16_t filler_w2; uint16_t w; };
            struct { uint32_t filler_b1; uint8_t filler_b2; uint8_t filler_b3; uint8_t h; uint8_t b; };
        #else
            uint32_t d;
            uint16_t w;
            struct { uint8_t b; uint8_t h; };
        #endif
    };
} reg8_t;

#pragma pack( push, 1 )
typedef struct REXInfo
{
    union // use a union because some compilers don't otherwise optimize setting all to 0 at once for each instruction in 32-bit mode
    {
        struct { uint8_t W, R, X, B; };
        uint32_t All;
    };
} REXInfo_t;

typedef struct PrefixInfo
{
    union // use a union because some compilers don't otherwise optimize setting all to 0 at once for each instruction in 32-bit mode
    {
        struct { uint8_t rex, size, sse2_repeat, segment, address_size, reserved1, reserved2, reserved3; };
        uint64_t All;
    };
} PrefixInfo_t;
#pragma pack(pop)

// gnu on amd64 and x86 has 10-byte long doubles with the same format as x87 floating point (ieee80).
// msvc maps long double to 8-byte doubles, so use x87 emulation instead.
// gnu on non-amd64/x86 ISAs claim to have 80-bit long doubles, but I haven't been able to get them to work. they use 8-byte long doubles like msvc.
// clang++ v19.1.5 building with -mlong-double-80 exposes many bugs in their implementation and so is avoided here.

#if defined( __GNUC__ ) && ( defined( __amd64__ ) || defined( __i386__ ) )
#define NATIVE_X87_LONG_DOUBLE 1         // use native 10-byte x87 long doubles on amd64 and x86
#else
#define NATIVE_X87_LONG_DOUBLE 0         // use x87 emulation
#endif

typedef struct float80_t // 10-byte x87 floating point register
{
    public:
        uint8_t * get_bytes() { return bytes; }

        #if NATIVE_X87_LONG_DOUBLE
            static float80_t float80_from_ld( long double val ) { float80_t x; x.setld( val ); return x; }
            static float80_t float80_from_d( double val ) { float80_t x; x.setd( val ); return x; }
            static float80_t float80_from_f( float val ) { float80_t x; x.setf( val ); return x; }

            long double getld() { return ld; }
            void setld( long double val ) { ld = val; }
            double getd() { return (double) ld; }
            void setd( double val ) { ld = (long double) val; }
            float getf() { return (float) ld; }
            void setf( float val ) { ld = (long double) val; }
        #else
            static float80_t float80_from_d( double val ) { float80_t x; double_to_ieee80( val, x.bytes ); return x; }
            static float80_t float80_from_f( float val ) { float80_t x; double_to_ieee80( (double) val, x.bytes ); return x; }

            double getd() { return ieee80_to_double( bytes ); }
            void setd( double val ) { double_to_ieee80( val, bytes ); }
            float getf() { return (float) ieee80_to_double( bytes ); }
            void setf( float val ) { double_to_ieee80( (double) val, bytes ); }
        #endif
    private:
        union
        {
            #if NATIVE_X87_LONG_DOUBLE
                long double ld; // may be padded to 16 bytes, but with gcc on amd64/x86 the first 80 bits are in x87 ieee80 format
            #endif

            uint8_t bytes[ 10 ]; // little-endian x87 ieee80 80-bit
            uint64_t alignment_bytes[ 2 ]; // waste some space to get fast array references
        };
} float80_t;

// GCC 8 on ARM32 can exhaust a 2 GB Pi compiling run() alone when these
// helpers are expanded at every call site. Keep both Intel emulators on
// the main loop with out-of-line helpers on this host. Sanitizers also
// generate large amounts of instrumentation at each inlined call.
#if defined( __arm__ ) || defined( _M_ARM ) || defined( X64_SANITIZE )
    #define X64_DISPATCH_HELPER not_inlined
#else
    #define X64_DISPATCH_HELPER always_inlined
#endif

#if defined( NDEBUG ) && !defined( X64_NO_FAST_TIER ) && !defined( __arm__ ) && !defined( _M_ARM )
    #define X64_FAST_TIER 1
    struct lazy_flags;
    struct fast_rm;
#endif

struct x64
{
    static const size_t rax =  0;
    static const size_t rcx =  1;
    static const size_t rdx =  2;
    static const size_t rbx =  3;
    static const size_t rsp =  4;
    static const size_t rbp =  5;
    static const size_t rsi =  6;
    static const size_t rdi =  7;
    static const size_t r8 =   8;
    static const size_t r9 =   9;
    static const size_t r10 = 10;
    static const size_t r11 = 11;
    static const size_t r12 = 12;
    static const size_t r13 = 13;
    static const size_t r14 = 14;
    static const size_t r15 = 15;

    static const size_t res = 0;
    static const size_t rcs = 1;
    static const size_t rss = 2;
    static const size_t rds = 3;
    static const size_t rfs = 4;
    static const size_t rgs = 5;

    bool trace_instructions( bool trace );         // enable/disable tracing each instruction
    void end_emulation( void );                    // make the emulator return at the start of the next instruction
    uint64_t run( void );

    x64( vector<uint8_t> & memory, uint64_t base_address, uint64_t start, uint64_t stack_commit, uint64_t top_of_stack )
    {
        memset( this, 0, sizeof( *this ) );
        mode32 = false;                            // start in 64-bit long mode
        x87_fpu_control_word = 0x37f;              // hardware boots in this state
        fp_tag_empty = 0xff;                       // and with every x87 register empty
        mxcsr = 0x1f80;                            // the abi's initial state: every sse exception masked, round to nearest
        rip = start;                               // execution starts here
        stack_size = stack_commit;                 // remember how much of the top of RAM is allocated to the stack
        stack_top = top_of_stack;                  // where the stack started
        regs[ rsp ].q = top_of_stack;              // points at argc with argv, penv, and aux records above it
        base = base_address;                       // lowest valid address in the app's address space, maps to offset 0 in mem
        mem = memory.data();                       // save the pointer, but don't take ownership
        mem_size = memory.size();
        beyond = mem + memory.size();              // addresses beyond and later are illegal
        membase = mem - base;                      // real pointer to the start of the app's memory (prior to offset)
    } //x64

    uint8_t * mem;
    uint8_t * beyond;
    uint64_t base;
    uint8_t * membase;                             // host pointer to base of vm's memory
    uint64_t stack_size;
    uint64_t stack_top;
    uint64_t mem_size;

    uint64_t getoffset( uint64_t address )
    {
        return address - base;
    } //getoffset

    uint64_t get_vm_address( uint64_t offset )
    {
        return base + offset;
    } //get_vm_address

    uint64_t host_to_vm_address( void * p )
    {
        return (uint64_t) ( (uint8_t *) p - mem + base );
    } //host_to_vm_address

    inline uint8_t * getmem( uint64_t offset )
    {
        #ifdef NDEBUG
            return membase + offset;
        #else
            uint8_t * r = membase + offset;

            if ( r >= beyond )
                emulator_hard_termination( *this, "memory reference beyond address space:", offset );

            if ( r < mem )
                emulator_hard_termination( *this, "memory reference prior to address space:", offset );

            return r;
        #endif
    } //getmem

    bool is_address_valid( uint64_t offset )
    {
        uint8_t * r = membase + offset;
        return ( ( r < beyond ) && ( r >= mem ) );
    } //is_address_valid

    // Guest x86 memory can be unaligned, even on hosts requiring alignment.
    #ifdef TARGET_BIG_ENDIAN
        uint64_t getui64( uint64_t o ) { uint64_t x; memcpy( &x, getmem( o ), sizeof( x ) ); return flip_endian64( x ); }
        uint32_t getui32( uint64_t o ) { uint32_t x; memcpy( &x, getmem( o ), sizeof( x ) ); return flip_endian32( x ); }
        uint16_t getui16( uint64_t o ) { uint16_t x; memcpy( &x, getmem( o ), sizeof( x ) ); return flip_endian16( x ); }
        float getfloat( uint64_t o ) { uint32_t x = getui32( o ); float f; memcpy( &f, &x, sizeof( f ) ); return f; }
        double getdouble( uint64_t o ) { uint64_t x = getui64( o ); double d; memcpy( &d, &x, sizeof( d ) ); return d; }

        void setui64( uint64_t o, uint64_t val ) { val = flip_endian64( val ); memcpy( getmem( o ), &val, sizeof( val ) ); }
        void setui32( uint64_t o, uint32_t val ) { val = flip_endian32( val ); memcpy( getmem( o ), &val, sizeof( val ) ); }
        void setui16( uint64_t o, uint16_t val ) { val = flip_endian16( val ); memcpy( getmem( o ), &val, sizeof( val ) ); }
        void setfloat( uint64_t o, float val ) { uint32_t x; memcpy( &x, &val, sizeof( x ) ); setui32( o, x ); }
        void setdouble( uint64_t o, double val ) { uint64_t x; memcpy( &x, &val, sizeof( x ) ); setui64( o, x ); }
    #else
        uint64_t getui64( uint64_t o ) { uint64_t x; memcpy( &x, getmem( o ), sizeof( x ) ); return x; }
        uint32_t getui32( uint64_t o ) { uint32_t x; memcpy( &x, getmem( o ), sizeof( x ) ); return x; }
        uint16_t getui16( uint64_t o ) { uint16_t x; memcpy( &x, getmem( o ), sizeof( x ) ); return x; }
        float getfloat( uint64_t o ) { float x; memcpy( &x, getmem( o ), sizeof( x ) ); return x; }
        double getdouble( uint64_t o ) { double x; memcpy( &x, getmem( o ), sizeof( x ) ); return x; }

        void setui64( uint64_t o, uint64_t val ) { memcpy( getmem( o ), &val, sizeof( val ) ); }
        void setui32( uint64_t o, uint32_t val ) { memcpy( getmem( o ), &val, sizeof( val ) ); }
        void setui16( uint64_t o, uint16_t val ) { memcpy( getmem( o ), &val, sizeof( val ) ); }
        void setfloat( uint64_t o, float val ) { memcpy( getmem( o ), &val, sizeof( val ) ); }
        void setdouble( uint64_t o, double val ) { memcpy( getmem( o ), &val, sizeof( val ) ); }
    #endif

    inline uint8_t getui8( uint64_t o ) { return * (uint8_t *) getmem( o ); }
    inline void setui8( uint64_t o, uint8_t val ) { * (uint8_t *) getmem( o ) = val; }

    // group small / frequent items together for fewer cache lines

    reg8_t regs[ 16 ];              // rax, rcx, rdx, rbx, rsp, rbp, rsi, rdi, r8..r15
    uint64_t rip;                   // instruction pointer. always referenced as a .q, so don't use a reg8_t
    uint64_t rflags;                // C, n/a, P, n/a, A, n/a, Z, S,   :   T, I, D, O, IOPL+IOPL, n/a   :   RF, VM, AC, VIF, VIP, ID, 22.31 n/a
    PrefixInfo _prefix;
    uint64_t _instruction_start;    // rip where decoding of the current instruction started
    int64_t _displacement;
    REXInfo _rex;
    uint8_t _rm, _reg, _mod;
    uint8_t _sibScale, _sibIndex, _sibBase;
    bool mode32;                    // true for 32-bit CPU vs 64-bit

    vec16_t xregs[ 16 ];            // xmm0 through 15
    float80_t fregs[ 8 ];           // 80-bit numbers are stored in this fp stack, while math is done on a physical x87 with gnu or via emulation
    uint32_t mxcsr;
    uint16_t x87_fpu_control_word;  // for fldcw, fstcw/fnstcw. applies to sse as well as x87
    uint16_t x87_fpu_status_word;   // for fstsw/fnstsw.
    uint8_t fp_sp;                  // current stack pointer for fregs[]
    uint8_t fp_tag_empty;           // bit i is set when fregs[ i ] is empty. the rest of the tag word is computed from the values
    reg8_t sregs[ 6 ];              // segment registers es/cs/ss/ds/fs/gs. fs is used by glibc for thread state on x64 and on x32 it's gs. as a simplification, store and use the address the segment

    void Mode32( bool m32 ) { mode32 = m32; } // flip from 64-bit long mode to 32-bit compatibility mode for running 32-bit apps. or back.

    uint64_t & reg_fs() { return sregs[ rfs ].q; }
    uint64_t & reg_gs() { return sregs[ rgs ].q; }

    void TraceDecoding()
    {
        printf( "instruction_start: %#" PRIx64 "\n", _instruction_start );
        printf( "displacement %" PRId64 " == %#" PRIx64 "\n", _displacement, (uint64_t) _displacement );
        printf( "_rm %#x, _reg %#x, _mod %#x, _sibScale %#x, _sibIndex %#x, _sibBase %#x\n", _rm, _reg, _mod, _sibScale, _sibIndex, _sibBase );

        tracer.Trace( "instruction_start: %#llx\n", _instruction_start );
        tracer.Trace( "displacement %lld == %#llx\n", _displacement, _displacement );
        tracer.Trace( "_rm %#x, _reg %#x, _mod %#x, _sibScale %#x, _sibIndex %#x, _sibBase %#x\n", _rm, _reg, _mod, _sibScale, _sibIndex, _sibBase );
    } //TraceDecoding

private:
    void setflag_c( bool f ) { rflags &= ~( 1 << 0 );  rflags |= ( ( 0 != f ) << 0 );  } // carry
    void setflag_p( bool f ) { rflags &= ~( 1 << 2 );  rflags |= ( ( 0 != f ) << 2 );  } // parity even
    void setflag_a( bool f ) { rflags &= ~( 1 << 4 );  rflags |= ( ( 0 != f ) << 4 );  } // auxiliary carry
    void setflag_z( bool f ) { rflags &= ~( 1 << 6 );  rflags |= ( ( 0 != f ) << 6 );  } // zero
    void setflag_s( bool f ) { rflags &= ~( 1 << 7 );  rflags |= ( ( 0 != f ) << 7 );  } // signed
    void setflag_i( bool f ) { rflags &= ~( 1 << 9 );  rflags |= ( ( 0 != f ) << 9 );  } // interrupt
    void setflag_d( bool f ) { rflags &= ~( 1 << 10 ); rflags |= ( ( 0 != f ) << 10 ); } // direction
    void setflag_o( bool f ) { rflags &= ~( 1 << 11 ); rflags |= ( ( 0 != f ) << 11 ); } // overflow

    // The P flag bit (4) when the low byte has even parity. Bit n of 0x6996 is set when nibble n has odd parity.
    template <typename T> static always_inlined uint64_t parity_flag( T val )
    {
        uint32_t b = (uint8_t) val;
        return ( ( 0x6996 >> ( ( b ^ ( b >> 4 ) ) & 0xf ) ) & 1 ) ? 0 : 4;
    } //parity_flag

    // P, Z, and S as rflags bits for a result
    template <typename T> static always_inlined uint64_t psz_flags( T val )
    {
        return parity_flag( val ) | ( ( 0 == val ) ? 0x40 : 0 ) | ( highest_bit( val ) ? 0x80 : 0 );
    } //psz_flags

    template <typename T> always_inlined void set_PSZ( T val )
    {
        rflags = ( rflags & ~(uint64_t) 0xc4 ) | psz_flags( val );
    } //set_PSZ

    void reset_CO() { rflags &= ~0x801; }
    void setflag_CO( bool f ) { setflag_c( f ); setflag_o( f ); }
    void reset_CPAZSO() { rflags &= ~0x8d5; }

    bool flag_c() { return ( 0 != ( rflags & ( 1 << 0 ) ) );  } // carry
    bool flag_p() { return ( 0 != ( rflags & ( 1 << 2 ) ) );  } // parity even
    bool flag_a() { return ( 0 != ( rflags & ( 1 << 4 ) ) );  } // auxiliary carry
    bool flag_z() { return ( 0 != ( rflags & ( 1 << 6 ) ) );  } // zero
    bool flag_s() { return ( 0 != ( rflags & ( 1 << 7 ) ) );  } // signed
    bool flag_i() { return ( 0 != ( rflags & ( 1 << 9 ) ) );  } // interrupt
    bool flag_d() { return ( 0 != ( rflags & ( 1 << 10 ) ) ); } // direction
    bool flag_o() { return ( 0 != ( rflags & ( 1 << 11 ) ) ); } // overflow

    const char * render_flags()
    {
        static char buf[ 8 ];
        buf[ 0 ] = flag_c() ? 'C' : 'c';
        buf[ 1 ] = flag_p() ? 'P' : 'p';
        buf[ 2 ] = flag_a() ? 'A' : 'a';
        buf[ 3 ] = flag_z() ? 'Z' : 'z';
        buf[ 4 ] = flag_s() ? 'S' : 's';
        buf[ 5 ] = flag_d() ? 'D' : 'd';
        buf[ 6 ] = flag_o() ? 'O' : 'o';
        buf[ 7 ] = 0;
        return buf;
    } //render_flags

    always_inlined void decode_sib();
    always_inlined void decode_rex();
    X64_DISPATCH_HELPER void decode_rm();
    void clear_decoding()
    {
        _rex.All = 0;
        _rm = _reg = _mod = 0;
        _sibScale = _sibIndex = _sibBase = 0;
        _displacement = 0;
    } //clear_decoding

    // Prefix 0x67 in 64-bit mode could be applied here by accessing all registers including SIB as .d instead of .q.
    // In practice, it'll have no impact for apps build with clang++ and g++, so the performance cost isn't worth it.
    X64_DISPATCH_HELPER uint64_t effective_address()
    {
        uint64_t ea;

        if ( _mod < 3 )
        {
            if ( 4 == ( _rm & 7 ) ) // SIB byte is used
            {
                if ( 0 == _mod )
                {
                    if ( 4 == _sibIndex )
                    {
                        if ( 5 == ( _sibBase & 7 ) ) // [disp32]
                            ea = _displacement;
                        else // [base]
                            ea = regs[ _sibBase ].q;
                    }
                    else if ( 5 == ( _sibBase & 7 ) ) // [(index * s) + disp32]
                        ea = ( ( regs[ _sibIndex ].q << _sibScale ) + _displacement );
                    else // [base + (index * s)]
                        ea = regs[ _sibBase ].q + ( regs[ _sibIndex ].q << _sibScale );
                }
                else // ( 1 == _mod || 2 == _mod )
                {
                    if ( 4 == _sibIndex ) // [base + disp8]
                        ea = regs[ _sibBase ].q + _displacement;
                    else // [base + (index * s) + disp8]
                        ea = regs[ _sibBase ].q + ( regs[ _sibIndex ].q << _sibScale ) + _displacement;
                }
            }
            else if ( 0 == _mod )
            {
                if ( 5 == ( _rm & 7 ) ) // [rip + disp32] RIP-relative addressing. relative to the following instruction
                {
                    if ( mode32 )
                        ea = _displacement; // no rip-relative addressing in 32-bit mode
                    else
                        ea = rip + _displacement;
                }
                else // [ r/m ]
                {
                    assert( ( _rm <= 3 ) || ( _rm >= 6 && _rm <= 11 ) || ( _rm >= 14 && _rm <= 15 ) );
                    ea = regs[ _rm ].q;
                }
            }
            else // ( 1 == _mod || ( 2 == _mod ) // [r/m + disp8] or [r/m + disp32]
                ea = regs[ _rm ].q + _displacement;
        }
        else // [ r/m ]
            ea = regs[ _rm ].q;

        if ( 0 != _prefix.segment )
        {
            if ( 0x64 == _prefix.segment )
                ea += sregs[ rfs ].q;
            else if ( 0x65 == _prefix.segment )
                ea += sregs[ rgs ].q;
            else
                unhandled();
        }

        return lower32_address( ea );
    } //effective_address

    // the operand size prefix makes pushes and pops 16-bit, except that rex.w overrides it

    inline bool stack16() const { return ( 0x66 == _prefix.size ) && ( mode32 || ( 0 == ( _prefix.rex & 8 ) ) ); }

    // near calls and returns ignore the operand size prefix in 64-bit mode. compilers pad calls to __tls_get_addr with it

    inline void near_branch() { if ( !mode32 ) _prefix.size = 0; }

    inline uint64_t pop()
    {
        if ( stack16() )
        {
            uint16_t val = getui16( regs[ rsp ].q );
            regs[ rsp ].q += 2;
            return val;
        }

        if ( mode32 )
        {
            uint32_t val = getui32( regs[ rsp ].q );
            regs[ rsp ].q += 4;
            return val;
        }

        uint64_t val = getui64( regs[ rsp ].q );
        regs[ rsp ].q += 8;
        return val;
    } //pop

    inline void push( uint64_t val )
    {
        if ( stack16() )
        {
            regs[ rsp ].q -= 2;
            setui16( regs[ rsp ].q, (uint16_t) val );
        }
        else if ( mode32 )
        {
            regs[ rsp ].q -= 4;
            setui32( regs[ rsp ].q, (uint32_t) val );
        }
        else
        {
            regs[ rsp ].q -= 8;
            setui64( regs[ rsp ].q, val );
        }
    } //push

    template <typename T> always_inlined T op_add( T lhs, T rhs, bool carry = false );
    template <typename T> always_inlined T op_sub( T lhs, T rhs, bool carry = false );
    template <typename T> always_inlined T op_or( T lhs, T rhs );
    template <typename T> always_inlined T op_and( T lhs, T rhs );
    template <typename T> always_inlined T op_xor( T lhs, T rhs );
    template <typename T> X64_DISPATCH_HELPER void do_math( uint8_t math, T * pdst, T src );

    void op_stos( uint8_t width );
    void op_lods( uint8_t width );
    void op_movs( uint8_t width );
    void op_cmps( uint8_t width );
    void op_scas( uint8_t width );
    void op_btX( uint8_t op );

    inline uint8_t get_rip8() { return getui8( rip++ ); }
    inline uint16_t get_rip16() { uint16_t val = getui16( rip ); rip += 2; return val; }
    inline uint32_t get_rip32() { uint32_t val = getui32( rip ); rip += 4; return val; }
    inline uint64_t get_rip64() { uint64_t val = getui64( rip ); rip += 8; return val; }

    inline uint8_t get_reg8()
    {
        if ( 0 == _prefix.rex && _reg >= 4 )
        {
            assert( _reg <= 7 );
            return regs[ _reg & 3 ].h;
        }
        return regs[ _reg ].b;
    } //get_reg8

    inline void set_reg8( uint8_t val )
    {
        if ( 0 == _prefix.rex && _reg >= 4 )
        {
            assert( _reg <= 7 );
            regs[ _reg & 3 ].h = val;
        }
        else
            regs[ _reg ].b = val;
    } //set_reg8

    inline uint8_t * get_reg_ptr8()
    {
        if ( ( 0 == _prefix.rex ) && ( _reg >= 4 ) )
        {
            assert( _reg <= 7 );
            return ( & regs[ _reg & 3 ].h ); // ah, ch, dh, bh
        }

        return & regs[ _reg ].b;
    } //get_reg_ptr8

    X64_DISPATCH_HELPER uint8_t * get_rm_ptr8()
    {
        if ( _mod < 3 )
            return getmem( effective_address() );

        if ( ( 0 == _prefix.rex ) && ( _rm >= 4 ) )
        {
            assert( _rm <= 7 );
            return ( & regs[ _rm & 3 ].h ); // ah, ch, dh, bh
        }

        return & regs[ _rm ].b;
    } //get_rm_ptr8

    inline uint64_t get_rm() { return _rex.W ? get_rm64() : ( 0x66 == _prefix.size ) ? get_rm16() : get_rm32(); }

    X64_DISPATCH_HELPER uint8_t get_rm8()
    {
        if ( _mod < 3 )
            return getui8( effective_address() );

        if ( ( 0 == _prefix.rex ) && ( _rm >= 4 ) )
        {
            assert( _rm <= 7 );
            return ( regs[ _rm & 3 ].h ); // ah, ch, dh, bh
        }

        return regs[ _rm ].b;
    } //get_rm8

    X64_DISPATCH_HELPER uint16_t get_rm16()
    {
        if ( _mod < 3 )
            return getui16( effective_address() );

        return regs[ _rm ].w;
    } //get_rm16

    X64_DISPATCH_HELPER uint32_t get_rm32()
    {
        if ( _mod < 3 )
            return getui32( effective_address() );

        return regs[ _rm ].d;
    } //get_rm32

    X64_DISPATCH_HELPER uint64_t get_rm64()
    {
        if ( _mod < 3 )
            return getui64( effective_address() );

        return regs[ _rm ].q;
    } //get_rm64

    inline double get_rmdouble()
    {
        assert( _mod < 3 );
        return getdouble( effective_address() );
    } //get_rmdouble

    inline float get_rmfloat()
    {
        assert( _mod < 3 );
        return getfloat( effective_address() );
    } //get_rmfloat

    X64_DISPATCH_HELPER void set_rm8( uint8_t val )
    {
        if ( _mod < 3 )
            setui8( effective_address(), val );
        else
        {
            if ( 0 == _prefix.rex && _rm >= 4 )
            {
                assert( _rm <= 7 );
                regs[ _rm & 3 ].h = val; // ah, ch, dh, bh
            }
            else
                regs[ _rm ].b = val;
        }
    } //set_rm8

    X64_DISPATCH_HELPER void set_rm16( uint16_t val )
    {
        if ( _mod < 3 )
            setui16( effective_address(), val );
        else
            regs[ _rm ].w = val;
    } //set_rm16

    X64_DISPATCH_HELPER void set_rm32( uint32_t val )
    {
        if ( _mod < 3 )
            setui32( effective_address(), val );
        else
            regs[ _rm ].q = val; // in 64-bit mode every write to a 32-bit register zero-extends it
    } //set_rm32

    // rep string instructions count with the register selected by the address size:
    // rcx (ecx with 0x67) in 64-bit mode, ecx (cx with 0x67) in 32-bit mode. With a 32-bit
    // address size in 64-bit mode, rcx and the index registers the instruction uses are
    // zero-extended even when the count starts at zero.

    inline void rep_start( bool uses_rsi, bool uses_rdi )
    {
        if ( !mode32 && 0x67 == _prefix.address_size )
        {
            regs[ rcx ].q = regs[ rcx ].d;
            if ( uses_rsi )
                regs[ rsi ].q = regs[ rsi ].d;
            if ( uses_rdi )
                regs[ rdi ].q = regs[ rdi ].d;
        }
    } //rep_start

    inline uint64_t rep_count()
    {
        if ( mode32 )
            return ( 0x67 == _prefix.address_size ) ? regs[ rcx ].w : regs[ rcx ].d;
        return ( 0x67 == _prefix.address_size ) ? regs[ rcx ].d : regs[ rcx ].q;
    } //rep_count

    inline void rep_decrement()
    {
        if ( mode32 )
        {
            if ( 0x67 == _prefix.address_size )
                regs[ rcx ].w--;
            else
                regs[ rcx ].d--;
        }
        else if ( 0x67 == _prefix.address_size )
            regs[ rcx ].q = (uint32_t) ( regs[ rcx ].d - 1 );
        else
            regs[ rcx ].q--;
    } //rep_decrement

    X64_DISPATCH_HELPER void set_rm64( uint64_t val )
    {
        if ( _mod < 3 )
            setui64( effective_address(), val );
        else
            regs[ _rm ].q = val;
    } //set_rm64

    inline void set_rmdouble( double val )
    {
        assert( _mod < 3 );
        setdouble( effective_address(), val );
    } //set_rmdouble

    inline void set_rmfloat( float val )
    {
        assert( _mod < 3 );
        setfloat( effective_address(), val );
    } //set_rmfloat

    uint8_t get_rmx8( uint32_t e )
    {
        assert( e < 16 );
        if ( _mod < 3 )
            return getui8( effective_address() + e );
        return xregs[ _rm ].get8( e );
    } //get_rmx8

    uint16_t get_rmx16( uint32_t e )
    {
        assert( e < 8 );
        if ( _mod < 3 )
            return getui16( effective_address() + 2 * e );
        return xregs[ _rm ].get16( e );
    } //get_rmx16

    uint32_t get_rmx32( uint32_t e )
    {
        assert( e < 4 );
        if ( _mod < 3 )
            return getui32( effective_address() + 4 * e );
        return xregs[ _rm ].get32( e );
    } //get_rmx32

    uint64_t get_rmx64( uint32_t e )
    {
        assert( e < 2 );
        if ( _mod < 3 )
            return getui64( effective_address() + 8 * e );
        return xregs[ _rm ].get64( e );
    } //get_rmx64

    double get_rmxdouble( uint32_t e )
    {
        assert( e < 2 );
        if ( _mod < 3 )
            return getdouble( effective_address() + 8 * e );
        return xregs[ _rm ].getd( e );
    } //get_rmxdouble

    float get_rmxfloat( uint32_t e )
    {
        assert( e < 4 );
        if ( _mod < 3 )
            return getfloat( effective_address() + 4 * e );
        return xregs[ _rm ].getf( e );
    } //get_rmxfloat

    void set_rmx32( uint32_t e, uint32_t val )
    {
        assert( e < 4 );
        if ( _mod < 3 )
            setui32( effective_address() + e * 4, val );
        else
            xregs[ _rm ].set32( e, val );
    } //set_rmx32

    void set_rmxfloat( uint32_t e, float val )
    {
        assert( e < 4 );
        if ( _mod < 3 )
            setfloat( effective_address() + e * 4, val );
        else
            xregs[ _rm ].setf( e, val );
    } //set_rmxfloat

    void set_rmx32_2( uint32_t val, uint32_t val2 )
    {
        if ( _mod < 3 )
        {
            uint64_t ea = effective_address();
            setui32( ea, val );
            setui32( 4 + ea, val2 );
        }
        else
        {
            xregs[ _rm ].set32( 0, val );
            xregs[ _rm ].set32( 1, val2 );
        }
    } //set_rmx32_2

    void set_rmx64( uint32_t e, uint64_t val )
    {
        assert( e < 2 );
        if ( _mod < 3 )
            setui64( effective_address() + e * 8, val );
        else
            xregs[ _rm ].set64( e, val );
    } //set_rmx64

    void set_rmx64_2( uint64_t val, uint64_t val2 )
    {
        if ( _mod < 3 )
        {
            uint64_t ea = effective_address();
            setui64( ea, val );
            setui64( 8 + ea, val2 );
        }
        else
        {
            xregs[ _rm ].set64( 0, val );
            xregs[ _rm ].set64( 1, val2 );
        }
    } //set_rmx64_2

    void set_rmx32_4( uint32_t val, uint32_t val2, uint32_t val3, uint32_t val4 )
    {
        if ( _mod < 3 )
        {
            uint64_t ea = effective_address();
            setui32( ea, val );
            setui32( 4 + ea, val2 );
            setui32( 8 + ea, val3 );
            setui32( 12 + ea, val4 );
        }
        else
        {
            xregs[ _rm ].set32( 0, val );
            xregs[ _rm ].set32( 1, val2 );
            xregs[ _rm ].set32( 2, val3 );
            xregs[ _rm ].set32( 3, val4 );
        }
    } //set_rmx32

    uint8_t op_width() { return ( _rex.W ? 8 : ( 0x66 == _prefix.size ) ? 2 : 4 ); }
    uint8_t op_width_def64() { return ( ( 0x66 == _prefix.size ) ? 2 : mode32 ? 4 : 8 ); } // for push/pop/etc.
    const char * rm_displacement_string();
    const char * rm_string( uint8_t width, bool is_xmm = false );
    const char * register_name( uint8_t reg, uint8_t width = 8, bool is_xmm = false );

    X64_DISPATCH_HELPER bool check_condition( uint8_t condition );
    uint32_t compare_f80_floating( float80_t a, float80_t b );
    template <typename T> inline uint32_t compare_floating( T a, T b );
    bool floating_f80_comparison_true( float80_t a, float80_t b, uint8_t predicate );
    template <typename T> inline bool floating_comparison_true( T a, T b, uint8_t predicate );
    void set_eflags_from_fcc( uint32_t fcc );

    template <typename T> X64_DISPATCH_HELPER void op_shift( T * pval, uint8_t operation, uint8_t amount );
    template <typename T> void op_rol( T * pval, uint8_t amount );
    template <typename T> void op_ror( T * pval, uint8_t amount );
    template <typename T> void op_rcl( T * pval, uint8_t amount );
    template <typename T> void op_rcr( T * pval, uint8_t amount );
    template <typename T> void op_sal( T * pval, uint8_t amount ); // aka shl
    template <typename T> void op_shr( T * pval, uint8_t amount );
    template <typename T> void op_sar( T * pval, uint8_t amount );

    void push_fp( float80_t f80 );
    void push_fp( double val );
    float80_t pop_fp();
    float80_t peek_fp( uint8_t offset );
    void poke_fp( uint8_t offset, float80_t f80 );

    template <typename T> T handle_math_nan( T a, T b );
    #if NATIVE_X87_LONG_DOUBLE
        long double handle_math_nan( long double a, long double b ); // x87 chooses between two NaNs differently than sse
    #endif
    template <typename T> T do_fadd( T a, T b );
    template <typename T> T do_fsub( T a, T b );
    template <typename T> T do_fmul( T a, T b );
    template <typename T> T do_fdiv( T a, T b );

    // sse math honors the MXCSR rounding mode, FTZ, and DAZ, and sets its exception flags. See x64.cxx.
    enum { sse_op_add, sse_op_sub, sse_op_mul, sse_op_div, sse_op_sqrt };
    template <typename T> T sse_compute( uint8_t op, T a, T b );
    template <typename T> T sse_math_slow( uint8_t op, T a, T b );
    template <typename T> X64_DISPATCH_HELPER T sse_math( uint8_t op, T a, T b );
    template <typename T> T sse_fadd( T a, T b ) { return sse_math( (uint8_t) sse_op_add, a, b ); }
    template <typename T> T sse_fsub( T a, T b ) { return sse_math( (uint8_t) sse_op_sub, a, b ); }
    template <typename T> T sse_fmul( T a, T b ) { return sse_math( (uint8_t) sse_op_mul, a, b ); }
    template <typename T> T sse_fdiv( T a, T b ) { return sse_math( (uint8_t) sse_op_div, a, b ); }
    template <typename T> T sse_fsqrt( T a ) { return sse_math( (uint8_t) sse_op_sqrt, a, a ); }
    float sse_cvtsd2ss( double d );
    double sse_cvtss2sd( float f );
    template <typename T, typename F> T sse_to_int( F x, uint8_t rm );
    template <typename T> void sse_compare_operands( T & a, T & b, bool quiet_nan_is_invalid );
    template <typename T> uint32_t sse_comi( T a, T b, bool quiet_nan_is_invalid );
    template <typename T> T sse_min( T a, T b );
    template <typename T> T sse_max( T a, T b );
    template <typename T> T sse_from_int( int64_t v );

    float80_t do_f80_add( float80_t a, float80_t b );
    float80_t do_f80_sub( float80_t a, float80_t b );
    float80_t do_f80_mul( float80_t a, float80_t b );
    float80_t do_f80_div( float80_t a, float80_t b );
    void x87_set_flags( uint16_t sw );
    float80_t x87_binop( int op, float80_t a, float80_t b );
    float80_t x87_sqrt( float80_t x );
    float80_t x87_frndint( float80_t x );
    double x87_to_m64( float80_t x );
    float x87_to_m32( float80_t x );
    template <typename T> T x87_to_int( float80_t x, bool truncate );
    float80_t x87_load_m32( uint32_t x );
    float80_t x87_load_m64( uint64_t x );
    float80_t x87_operand_m32( uint32_t x );
    float80_t x87_operand_m64( uint64_t x );
    uint32_t x87_compare( float80_t a, float80_t b, bool quiet_nan_is_invalid );
    uint16_t x87_tag_word();
    void x87_set_tag_word( uint16_t tw );
    void x87_set_empty( uint8_t offset, bool empty );
    bool x87_is_empty( uint8_t offset ) { return 0 != ( fp_tag_empty & ( 1 << ( ( offset + fp_sp ) & 7 ) ) ); }
    void x87_init();
    uint32_t x87_store_env( uint64_t ea );
    uint32_t x87_load_env( uint64_t ea );
    void x87_fsave( uint64_t ea );
    void x87_frstor( uint64_t ea );
    void x87_fxsave( uint64_t ea );
    void x87_fxrstor( uint64_t ea );
    void x87_fxam();
    void x87_fxch( uint8_t offset );
    float80_t x87_constant( uint8_t which );
    void x87_fprem( bool ieee );
    void x87_fxtract();
    bool x87_trig_out_of_range();
    float80_t x87_f2xm1( float80_t x );
    float80_t x87_fyl2xp1( float80_t x, float80_t y );
    float80_t x87_fscale( float80_t a, float80_t b );
    void x87_fbstp( uint64_t ea );

    /*
        fp control word
        ---------------
        11-10  rounding control. 00 = nearest, 01 = round down, 10 = round up, 11 = round towards 0 / trunc
         9-8   precision control. 00 = float, 01 = reserved, 10 = double, 11 = extended 80-bit. used for intermediate results.
         7
         6
         5     exception mask: PM inexact result/precision
         4     exception mask: UM underflow
         3     exception mask: OM overflow
         2     exception mask: ZM zero divide
         1     exception mask: DM denormal operand
         0     excepiton mask: IM invalid operation

        fp status word
        --------------
        15    B    Busy (currently executing an instruction)
        14    C3   Condition Code. used for comparision and test for branching
        13-11 TOP  Top of stack pointer. points to st(0). same as fp_sp
        10    C2
         9    C1 / ES Either depending on the context. error summary status. If any unmasked exciption bit is set, eS is set.
         8    C0
         7    SF   stack fault flag. indicated fp stack overflow
         6    IF   interrupt request flag set. set if an unmasked exception is pending
         5    PE   precision exception
         4    UE   underflow exception
         3    OE   overflow exception
         2    ZE   zero divide exception
         1    DE   denormal operand exception
         0    IE   invalid operation exception (e.g. stack underflow, inf - inf, 0 * inf, etc.
    */

    void set_x87_status_bit( uint8_t bit, bool val )
    {
        uint16_t mask = ( 1 << bit );
        if ( val )
            x87_fpu_status_word |= mask;
        else
            x87_fpu_status_word &= ~ mask;
    } //set_x87_status_bit

    void set_x87_status_compare( uint32_t fcc );
    void set_x87_status_c0( bool val ) { set_x87_status_bit( 8, val ); }
    void set_x87_status_c1( bool val ) { set_x87_status_bit( 9, val ); }
    void set_x87_status_c2( bool val ) { set_x87_status_bit( 10, val ); }
    void set_x87_status_c3( bool val ) { set_x87_status_bit( 14, val ); }
    void set_x87_status_c320( bool b3, bool b2, bool b0 )
    {
        set_x87_status_c3( b3 );
        set_x87_status_c2( b2 );
        set_x87_status_c0( b0 );
    } //set_x87_status_c320

    void update_x87_status_top()
    {
        uint16_t mask = ( 7 << 11 );
        x87_fpu_status_word &= ~mask;
        x87_fpu_status_word |= ( fp_sp << 11 );
    } //update_x87_status_top

    uint8_t get_x87_rounding_mode() { return ( x87_fpu_control_word >> 10 ) & 3; }
    uint8_t get_mxcsr_rounding_mode() { return ( ( mxcsr >> 13 ) & 0x3 ); }

    inline uint64_t lower32_address( uint64_t a )
    {
        if ( mode32 )
            return 0xffffffff & a;
        return a;
    } //lower32_address

    #ifdef X64_FAST_TIER
        static uint64_t lazy_rflags( uint32_t kind, uint32_t sh, uint64_t a, uint64_t b, uint64_t flags );
        always_inlined void settle_flags( lazy_flags & lf );
        always_inlined bool lazy_carry( lazy_flags & lf );
        always_inlined bool lazy_condition( lazy_flags & lf, uint8_t condition );

        template <typename T> always_inlined T fast_get( uint32_t r );
        always_inlined void fast_set( uint32_t r, uint16_t val );
        always_inlined void fast_set( uint32_t r, uint32_t val );
        always_inlined void fast_set( uint32_t r, uint64_t val );
        always_inlined uint8_t * fast_reg8( uint32_t r, uint32_t rex );

        template <bool m32> always_inlined uint64_t fast_ea( uint8_t * & ip, uint32_t modrm, uint32_t rex, int imm_bytes );
        template <bool m32> always_inlined fast_rm fast_decode( uint8_t * & ip, uint32_t modrm, uint32_t rex, int imm_bytes );
        template <bool m32> always_inlined uint8_t * fast_decode8( uint8_t * & ip, uint32_t modrm, uint32_t rex, int imm_bytes );
        template <typename T> always_inlined T fast_read( const fast_rm & rm );
        template <typename T> always_inlined void fast_write( const fast_rm & rm, T val );
        template <bool m32> always_inlined vec16_t fast_read_xmm( uint8_t * & ip, uint32_t modrm, uint32_t rex, int imm_bytes );
        template <bool m32> always_inlined void fast_write_xmm( uint8_t * & ip, uint32_t modrm, uint32_t rex );
        template <bool m32> always_inlined uint64_t fast_read_xmm64( uint8_t * & ip, uint32_t modrm, uint32_t rex );
        template <bool m32> always_inlined uint32_t fast_read_xmm32( uint8_t * & ip, uint32_t modrm, uint32_t rex );
        template <bool m32> always_inlined void fast_push( uint64_t val );
        template <bool m32> always_inlined uint64_t fast_pop();

        template <typename T> always_inlined T fast_math( lazy_flags & lf, uint32_t math, T a, T b );
        template <typename T, bool m32> always_inlined void fast_math_rm_r( uint8_t * & ip, uint32_t rex, lazy_flags & lf, uint32_t math );
        template <typename T, bool m32> always_inlined void fast_math_r_rm( uint8_t * & ip, uint32_t rex, lazy_flags & lf, uint32_t math );
        template <typename T> always_inlined void fast_math_a_imm( uint8_t * & ip, lazy_flags & lf, uint32_t math );
        template <typename T, bool m32, bool imm8> always_inlined void fast_math_rm_imm( uint8_t * & ip, uint32_t rex, lazy_flags & lf );
        template <typename T, bool m32> always_inlined void fast_test_rm_r( uint8_t * & ip, uint32_t rex, lazy_flags & lf );
        template <typename T, bool m32> always_inlined void fast_mov_rm_r( uint8_t * & ip, uint32_t rex );
        template <typename T, bool m32> always_inlined void fast_mov_r_rm( uint8_t * & ip, uint32_t rex );
        template <typename T> always_inlined T fast_shift_value( lazy_flags & lf, uint32_t operation, T val, uint32_t shift );
        template <typename T, bool m32, int source> always_inlined bool fast_shift_rm( uint8_t * & ip, uint32_t rex, lazy_flags & lf );
        template <typename T> always_inlined void fast_incdec( lazy_flags & lf, const fast_rm & rm, bool dec );
        template <typename T, bool m32> always_inlined bool fast_f7( uint8_t * & ip, uint32_t rex, lazy_flags & lf );
        always_inlined uint32_t fast_imul( lazy_flags & lf, uint32_t a, uint32_t b );
        always_inlined uint64_t fast_imul( lazy_flags & lf, uint64_t a, uint64_t b );
        template <typename T> always_inlined void fast_ucomi( lazy_flags & lf, T a, T b, bool quiet_nan_is_invalid );

        template <bool m32> uint64_t run_fast();
    #endif

    void force_trace_xregs();
    void force_trace_xreg( uint32_t i );
    void trace_xreg( uint32_t i );
    void trace_xregs();
    void trace_fregs();
    void trace_state( void );                  // trace the machine's current status

    // mmx. the registers are the low 64 bits of fregs[]

    uint64_t get_mm( uint32_t r );
    void set_mm( uint32_t r, uint64_t x );
    bool is_mmx( uint8_t op1 );
    not_inlined void op_mmx( uint8_t op1 );
    void trace_mmx( uint8_t op1 );
    void unhandled( void );
};

