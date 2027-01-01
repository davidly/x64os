// MMX for the x64 emulator. x64.cxx includes this. The registers are the low 64 bits of the x87
// registers. These are the opcodes after 0x0f without the 0x66 prefix that makes them SSE2, plus conversions to and from SSE.

static bool is_mmx_0f( uint8_t op1 )
{
    static const uint32_t bits[ 8 ] = { 0, 0x00003400, 0, 0xc0ffcfff, 0, 0, 0xfffe0030, 0x7ffeffbf };
    return ( 0 != ( bits[ op1 >> 5 ] & ( 1u << ( op1 & 31 ) ) ) );
} //is_mmx_0f

// Other opcodes and prefixes are SSE2 or something else

bool x64::is_mmx( uint8_t op1 )
{
    if ( !is_mmx_0f( op1 ) )
        return false;
    if ( 0xd6 == op1 )
        return ( 0 != _prefix.sse2_repeat ); // f2 is movdq2q and f3 is movq2dq
    return ( 0 == _prefix.sse2_repeat ) && ( 0x66 != _prefix.size || 0x2a == op1 || 0x2c == op1 || 0x2d == op1 );
} //is_mmx

static always_inlined uint64_t mmx_endian( uint64_t x ) // fregs are stored in guest byte order
{
    #ifdef TARGET_BIG_ENDIAN
        return flip_endian64( x );
    #else
        return x;
    #endif
} //mmx_endian

uint64_t x64::get_mm( uint32_t r )
{
    uint64_t x;
    memcpy( &x, fregs[ r & 7 ].get_bytes(), 8 );
    return mmx_endian( x );
} //get_mm

void x64::set_mm( uint32_t r, uint64_t x )
{
    uint8_t * p = fregs[ r & 7 ].get_bytes();
    x = mmx_endian( x );
    memcpy( p, &x, 8 );
    p[ 8 ] = p[ 9 ] = 0xff;
} //set_mm

template <typename T, typename F> static always_inlined uint64_t mmx_each( uint64_t a, uint64_t b, F f ) // apply f to each pair of elements
{
    typedef std::make_unsigned_t<T> U;
    const uint32_t bits = 8 * sizeof( T );
    uint64_t r = 0;
    for ( uint32_t i = 0; i < 64; i += bits )
        r |= (uint64_t) (U) f( (T) (U) ( a >> i ), (T) (U) ( b >> i ) ) << i;
    return r;
} //mmx_each

template <typename T> static always_inlined uint64_t mmx_unpack( uint64_t a, uint64_t b ) // interleave the low halves
{
    const uint32_t bits = 8 * sizeof( T );
    uint64_t r = 0;
    for ( uint32_t i = 0; i < 32; i += bits )
        r |= ( (uint64_t) (T) ( a >> i ) << ( 2 * i ) ) | ( (uint64_t) (T) ( b >> i ) << ( 2 * i + bits ) );
    return r;
} //mmx_unpack

template <typename From, typename To> static always_inlined uint64_t mmx_pack( uint64_t a, uint64_t b ) // narrow a then b with saturation
{
    const uint32_t from = 8 * sizeof( From ), to = 8 * sizeof( To );
    uint64_t r = 0;
    for ( uint32_t i = 0; i < 128 / from; i++ )
    {
        From x = (From) ( ( ( i * from < 64 ) ? a : b ) >> ( ( i * from ) & 63 ) );
        r |= (uint64_t) (std::make_unsigned_t<To>) saturate<To>( x ) << ( i * to );
    }
    return r;
} //mmx_pack

template <typename T> static always_inlined uint64_t mmx_shift( uint32_t kind, uint64_t a, uint64_t count ) // 2 is right, 4 is arithmetic right, and 6 is left
{
    typedef std::make_unsigned_t<T> U;
    const uint32_t bits = 8 * sizeof( T );
    if ( 4 == kind )
    {
        uint32_t n = ( count >= bits ) ? bits - 1 : (uint32_t) count;
        return mmx_each<T>( a, 0, [n]( T x, T ) { return x >> n; } );
    }
    if ( count >= bits )
        return 0;
    uint32_t n = (uint32_t) count;
    return ( 2 == kind ) ? mmx_each<U>( a, 0, [n]( U x, U ) { return x >> n; } ) : mmx_each<U>( a, 0, [n]( U x, U ) { return (U) ( (uint64_t) x << n ); } );
} //mmx_shift

// Instructions that compute a new destination from both operands

static always_inlined uint64_t mmx_math( uint8_t op1, uint64_t a, uint64_t b, uint32_t imm )
{
    #define MMX_EACH( T, expression ) mmx_each<T>( a, b, []( T x, T y ) { (void) x; (void) y; return expression; } )

    uint64_t r = 0;
    switch ( op1 )
    {
        case 0x60: r = mmx_unpack<uint8_t>( a, b ); break;                      // punpcklbw
        case 0x61: r = mmx_unpack<uint16_t>( a, b ); break;                     // punpcklwd
        case 0x62: r = mmx_unpack<uint32_t>( a, b ); break;                     // punpckldq
        case 0x63: r = mmx_pack<int16_t, int8_t>( a, b ); break;                // packsswb
        case 0x64: r = MMX_EACH( int8_t, ( x > y ) ? -1 : 0 ); break;           // pcmpgtb
        case 0x65: r = MMX_EACH( int16_t, ( x > y ) ? -1 : 0 ); break;          // pcmpgtw
        case 0x66: r = MMX_EACH( int32_t, ( x > y ) ? -1 : 0 ); break;          // pcmpgtd
        case 0x67: r = mmx_pack<int16_t, uint8_t>( a, b ); break;               // packuswb
        case 0x68: r = mmx_unpack<uint8_t>( a >> 32, b >> 32 ); break;          // punpckhbw
        case 0x69: r = mmx_unpack<uint16_t>( a >> 32, b >> 32 ); break;         // punpckhwd
        case 0x6a: r = mmx_unpack<uint32_t>( a >> 32, b >> 32 ); break;         // punpckhdq
        case 0x6b: r = mmx_pack<int32_t, int16_t>( a, b ); break;               // packssdw
        case 0x6f: r = b; break;                                                // movq
        case 0x70:                                                              // pshufw
            for ( uint32_t i = 0; i < 4; i++ )
                r |= ( ( b >> ( 16 * ( ( imm >> ( 2 * i ) ) & 3 ) ) ) & 0xffff ) << ( 16 * i );
            break;
        case 0x74: r = MMX_EACH( uint8_t, ( x == y ) ? 0xff : 0 ); break;       // pcmpeqb
        case 0x75: r = MMX_EACH( uint16_t, ( x == y ) ? 0xffff : 0 ); break;    // pcmpeqw
        case 0x76: r = MMX_EACH( uint32_t, ( x == y ) ? 0xffffffff : 0 ); break; // pcmpeqd
        case 0xd1: r = mmx_shift<int16_t>( 2, a, b ); break;                    // psrlw
        case 0xd2: r = mmx_shift<int32_t>( 2, a, b ); break;                    // psrld
        case 0xd3: r = mmx_shift<int64_t>( 2, a, b ); break;                    // psrlq
        case 0xd4: r = a + b; break;                                            // paddq
        case 0xd5: r = MMX_EACH( int16_t, (int32_t) x * y ); break;             // pmullw
        case 0xd8: r = MMX_EACH( uint8_t, ( x > y ) ? x - y : 0 ); break;       // psubusb
        case 0xd9: r = MMX_EACH( uint16_t, ( x > y ) ? x - y : 0 ); break;      // psubusw
        case 0xda: r = MMX_EACH( uint8_t, ( x < y ) ? x : y ); break;           // pminub
        case 0xdb: r = a & b; break;                                            // pand
        case 0xdc: r = MMX_EACH( uint8_t, saturate<uint8_t>( x + y ) ); break;  // paddusb
        case 0xdd: r = MMX_EACH( uint16_t, saturate<uint16_t>( x + y ) ); break; // paddusw
        case 0xde: r = MMX_EACH( uint8_t, ( x > y ) ? x : y ); break;           // pmaxub
        case 0xdf: r = ~a & b; break;                                           // pandn
        case 0xe0: r = MMX_EACH( uint8_t, ( x + y + 1 ) >> 1 ); break;          // pavgb
        case 0xe1: r = mmx_shift<int16_t>( 4, a, b ); break;                    // psraw
        case 0xe2: r = mmx_shift<int32_t>( 4, a, b ); break;                    // psrad
        case 0xe3: r = MMX_EACH( uint16_t, ( (uint32_t) x + y + 1 ) >> 1 ); break; // pavgw
        case 0xe4: r = MMX_EACH( uint16_t, ( (uint32_t) x * y ) >> 16 ); break; // pmulhuw
        case 0xe5: r = MMX_EACH( int16_t, ( (int32_t) x * y ) >> 16 ); break;   // pmulhw
        case 0xe8: r = MMX_EACH( int8_t, saturate<int8_t>( x - y ) ); break;    // psubsb
        case 0xe9: r = MMX_EACH( int16_t, saturate<int16_t>( x - y ) ); break;  // psubsw
        case 0xea: r = MMX_EACH( int16_t, ( x < y ) ? x : y ); break;           // pminsw
        case 0xeb: r = a | b; break;                                            // por
        case 0xec: r = MMX_EACH( int8_t, saturate<int8_t>( x + y ) ); break;    // paddsb
        case 0xed: r = MMX_EACH( int16_t, saturate<int16_t>( x + y ) ); break;  // paddsw
        case 0xee: r = MMX_EACH( int16_t, ( x > y ) ? x : y ); break;           // pmaxsw
        case 0xef: r = a ^ b; break;                                            // pxor
        case 0xf1: r = mmx_shift<int16_t>( 6, a, b ); break;                    // psllw
        case 0xf2: r = mmx_shift<int32_t>( 6, a, b ); break;                    // pslld
        case 0xf3: r = mmx_shift<int64_t>( 6, a, b ); break;                    // psllq
        case 0xf4: r = (uint64_t) (uint32_t) a * (uint32_t) b; break;           // pmuludq
        case 0xf5:                                                              // pmaddwd
            for ( uint32_t i = 0; i < 64; i += 32 )
                r |= (uint64_t) ( (uint32_t) ( (int32_t) (int16_t) ( a >> i ) * (int16_t) ( b >> i ) ) +
                                  (uint32_t) ( (int32_t) (int16_t) ( a >> ( i + 16 ) ) * (int16_t) ( b >> ( i + 16 ) ) ) ) << i;
            break;
        case 0xf6:                                                              // psadbw
            for ( uint32_t i = 0; i < 64; i += 8 )
            {
                int32_t difference = (int32_t) (uint8_t) ( a >> i ) - (int32_t) (uint8_t) ( b >> i );
                r += (uint64_t) ( ( difference < 0 ) ? -difference : difference );
            }
            break;
        case 0xf8: r = MMX_EACH( uint8_t, x - y ); break;                       // psubb
        case 0xf9: r = MMX_EACH( uint16_t, x - y ); break;                      // psubw
        case 0xfa: r = MMX_EACH( uint32_t, x - y ); break;                      // psubd
        case 0xfb: r = a - b; break;                                            // psubq
        case 0xfc: r = MMX_EACH( uint8_t, x + y ); break;                       // paddb
        case 0xfd: r = MMX_EACH( uint16_t, x + y ); break;                      // paddw
        case 0xfe: r = MMX_EACH( uint32_t, x + y ); break;                      // paddd
        default: break;
    }
    return r;

    #undef MMX_EACH
} //mmx_math

// Execute the instruction. is_mmx() is true for it.

not_inlined void x64::op_mmx( uint8_t op1 )
{
    const uint8_t repeat = _prefix.sse2_repeat;

    if ( 0x77 == op1 ) // emms
    {
        fp_sp = 0;
        fp_tag_empty = 0xff;
        return;
    }

    decode_rm();
    const uint8_t imm = ( ( op1 >= 0x70 && op1 <= 0x73 ) || 0xc4 == op1 || 0xc5 == op1 ) ? get_rip8() : 0; // first, since addresses can be relative to rip
    const bool is_reg = ( 3 == _mod );
    const uint32_t d = _reg & 7;
    uint64_t r = 0;
    bool write = true; // r goes in register d

    if ( 0x2a == op1 ) // cvtpi2ps and cvtpi2pd
    {
        uint64_t b = is_reg ? get_mm( _rm ) : getui64( effective_address() );
        int32_t low = (int32_t) b, high = (int32_t) ( b >> 32 );
        if ( 0x66 == _prefix.size )
        {
            xregs[ _reg ].setd( 0, (double) low );
            xregs[ _reg ].setd( 1, (double) high );
        }
        else
        {
            xregs[ _reg ].setf( 0, sse_from_int<float>( low ) );
            xregs[ _reg ].setf( 1, sse_from_int<float>( high ) );
        }
        if ( !is_reg )
            return;
        write = false;
    }
    else if ( 0x2c == op1 || 0x2d == op1 ) // cvt(t)ps2pi and cvt(t)pd2pi
    {
        uint8_t rounding = ( 0x2c == op1 ) ? (uint8_t) ROUNDING_MODE_TRUNCATE : get_mxcsr_rounding_mode();
        uint32_t low, high;
        if ( 0x66 == _prefix.size )
        {
            double x = get_rmxdouble( 0 ), y = get_rmxdouble( 1 );
            low = sse_to_int<int32_t>( x, rounding );
            high = sse_to_int<int32_t>( y, rounding );
        }
        else
        {
            float x = get_rmxfloat( 0 ), y = get_rmxfloat( 1 );
            low = sse_to_int<int32_t>( x, rounding );
            high = sse_to_int<int32_t>( y, rounding );
        }
        r = ( (uint64_t) high << 32 ) | low;
    }
    else if ( 0xd6 == op1 ) // movdq2q and movq2dq
    {
        if ( !is_reg )
            unhandled();
        if ( 0xf2 == repeat )
            r = xregs[ _rm ].get64( 0 );
        else
        {
            uint64_t x = get_mm( _rm );
            xregs[ _reg ].set64( 0, x );
            xregs[ _reg ].set64( 1, 0 );
            write = false;
        }
    }
    else if ( 0x6e == op1 ) // movd and movq from a general register or memory
        r = _rex.W ? get_rm64() : get_rm32();
    else if ( 0x7e == op1 ) // and to one
    {
        if ( _rex.W )
            set_rm64( get_mm( d ) );
        else
            set_rm32( (uint32_t) get_mm( d ) );
        write = false;
    }
    else if ( 0x7f == op1 || 0xe7 == op1 ) // movq and movntq
    {
        if ( !is_reg )
            setui64( effective_address(), get_mm( d ) );
        else if ( 0x7f == op1 )
            set_mm( _rm, get_mm( d ) );
        else
            unhandled();
        write = false;
    }
    else if ( op1 >= 0x71 && op1 <= 0x73 ) // shift by an immediate
    {
        if ( !is_reg || ( 2 != d && 6 != d && ( 4 != d || 0x73 == op1 ) ) )
            unhandled();
        uint64_t a = get_mm( _rm );
        r = ( 0x71 == op1 ) ? mmx_shift<int16_t>( d, a, imm ) : ( 0x72 == op1 ) ? mmx_shift<int32_t>( d, a, imm ) : mmx_shift<int64_t>( d, a, imm );
        set_mm( _rm, r );
        write = false;
    }
    else if ( 0xc4 == op1 ) // pinsrw
    {
        uint64_t val = is_reg ? regs[ _rm ].w : getui16( effective_address() );
        uint32_t shift = ( imm & 3 ) * 16;
        r = ( get_mm( d ) & ~( 0xffffull << shift ) ) | ( val << shift );
    }
    else if ( 0xc5 == op1 || 0xd7 == op1 ) // pextrw and pmovmskb
    {
        if ( !is_reg )
            unhandled();
        uint64_t b = get_mm( _rm );
        if ( 0xc5 == op1 )
            regs[ _reg ].q = (uint16_t) ( b >> ( ( imm & 3 ) * 16 ) );
        else
        {
            uint32_t mask = 0;
            for ( uint32_t i = 0; i < 8; i++ )
                mask |= (uint32_t) ( ( b >> ( 8 * i + 7 ) ) & 1 ) << i;
            regs[ _reg ].q = mask;
        }
        write = false;
    }
    else if ( 0xf7 == op1 ) // maskmovq
    {
        if ( !is_reg )
            unhandled();
        uint64_t mask = get_mm( _rm ), a = get_mm( d );
        uint64_t address = lower32_address( ( 0x67 == _prefix.address_size && !mode32 ) ? regs[ rdi ].d : regs[ rdi ].q );
        for ( uint32_t i = 0; i < 8; i++ )
            if ( mask & ( 0x80ull << ( 8 * i ) ) )
                setui8( address + i, (uint8_t) ( a >> ( 8 * i ) ) );
        write = false;
    }
    else
    {
        uint64_t a = get_mm( d ), b;
        if ( is_reg )
            b = get_mm( _rm );
        else if ( op1 >= 0x60 && op1 <= 0x62 )
            b = getui32( effective_address() );
        else
            b = getui64( effective_address() );

        r = mmx_math( op1, a, b, imm );
    }

    if ( write )
        set_mm( d, r );
    fp_sp = 0;          // using MMX makes every x87 register valid and the first one the top
    fp_tag_empty = 0;
} //op_mmx

void x64::trace_mmx( uint8_t op1 )
{
    static const char * const names_60[] = { "punpcklbw", "punpcklwd", "punpckldq", "packsswb", "pcmpgtb", "pcmpgtw", "pcmpgtd", "packuswb",
                                             "punpckhbw", "punpckhwd", "punpckhdq", "packssdw", "", "", "movd", "movq",
                                             "pshufw", "", "", "", "pcmpeqb", "pcmpeqw", "pcmpeqd", "emms", "", "", "", "", "", "", "movd", "movq" };
    static const char * const names_d0[] = { "", "psrlw", "psrld", "psrlq", "paddq", "pmullw", "", "pmovmskb",
                                             "psubusb", "psubusw", "pminub", "pand", "paddusb", "paddusw", "pmaxub", "pandn",
                                             "pavgb", "psraw", "psrad", "pavgw", "pmulhuw", "pmulhw", "", "movntq",
                                             "psubsb", "psubsw", "pminsw", "por", "paddsb", "paddsw", "pmaxsw", "pxor",
                                             "", "psllw", "pslld", "psllq", "pmuludq", "pmaddwd", "psadbw", "maskmovq",
                                             "psubb", "psubw", "psubd", "psubq", "paddb", "paddw", "paddd", "" };
    if ( 0x77 == op1 )
    {
        tracer.Trace( "emms\n" );
        return;
    }

    decode_rm();
    const bool is_reg = ( 3 == _mod );
    const bool packed_double = ( 0x66 == _prefix.size );
    char mm[ 8 ], operand[ 8 ];
    snprintf( mm, sizeof( mm ), "mm%u", _reg & 7u );
    snprintf( operand, sizeof( operand ), "mm%u", _rm & 7u );

    if ( 0x2a == op1 )
        tracer.Trace( "%s %s, %s\n", packed_double ? "cvtpi2pd" : "cvtpi2ps", xmm_names[ _reg ], is_reg ? operand : rm_string( 8 ) );
    else if ( 0x2c == op1 || 0x2d == op1 )
        tracer.Trace( "cvt%sp%c2pi %s, %s\n", ( 0x2c == op1 ) ? "t" : "", packed_double ? 'd' : 's', mm, rm_string( 8, true ) );
    else if ( 0xd6 == op1 )
    {
        if ( 0xf2 == _prefix.sse2_repeat )
            tracer.Trace( "movdq2q %s, %s\n", mm, xmm_names[ _rm ] );
        else
            tracer.Trace( "movq2dq %s, %s\n", xmm_names[ _reg ], operand );
    }
    else if ( 0x6e == op1 )
        tracer.Trace( "%s %s, %s\n", _rex.W ? "movq" : "movd", mm, rm_string( _rex.W ? 8 : 4 ) );
    else if ( 0x7e == op1 )
        tracer.Trace( "%s %s, %s\n", _rex.W ? "movq" : "movd", rm_string( _rex.W ? 8 : 4 ), mm );
    else if ( 0x7f == op1 || 0xe7 == op1 )
        tracer.Trace( "%s %s, %s\n", ( 0x7f == op1 ) ? "movq" : "movntq", is_reg ? operand : rm_string( 8 ), mm );
    else if ( op1 >= 0x71 && op1 <= 0x73 )
    {
        const char width = ( 0x71 == op1 ) ? 'w' : ( 0x72 == op1 ) ? 'd' : 'q';
        tracer.Trace( "ps%s%c %s, %#x\n", ( 2 == _reg ) ? "rl" : ( 4 == _reg ) ? "ra" : "ll", width, operand, get_rip8() );
    }
    else if ( 0xc4 == op1 )
    {
        const char * from = rm_string( is_reg ? 4 : 2 );
        tracer.Trace( "pinsrw %s, %s, %#x\n", mm, from, get_rip8() );
    }
    else if ( 0xc5 == op1 )
        tracer.Trace( "pextrw %s, %s, %#x\n", register_name( _reg, 4 ), operand, get_rip8() );
    else if ( 0xd7 == op1 )
        tracer.Trace( "pmovmskb %s, %s\n", register_name( _reg, 4 ), operand );
    else
    {
        const char * from = is_reg ? operand : rm_string( ( op1 >= 0x60 && op1 <= 0x62 ) ? 4 : 8 );
        if ( 0x70 == op1 )
            tracer.Trace( "pshufw %s, %s, %#x\n", mm, from, get_rip8() );
        else
            tracer.Trace( "%s %s, %s\n", ( op1 < 0x80 ) ? names_60[ op1 - 0x60 ] : names_d0[ op1 - 0xd0 ], mm, from );
    }
} //trace_mmx
