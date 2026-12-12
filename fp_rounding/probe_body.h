#include <stdint.h>
#include <stdio.h>
#include <string.h>

struct Case { int kind, op, rc, pc, env; unsigned char a[16], b[16]; };
enum { SSE_D, SSE_F, X87, FST64, FST32, FIST32, FIST64, FISTT32, FRNDINT,
       CVTSD2SI, CVTTSD2SI, CVTSS2SI, CVTSD2SI64, CVTSD2SS, ROUNDSD };
