/* Arithmetic the 6502 has no instructions for, and random numbers. */
#include "game.h"
#include "funcs.h"

/* The original adds and subtracts numbers from a table of squares. */
u16 multiply(u8 a, u8 b) { return a * b; }

/* some callers read what it leaves in the temporaries */
static u16 multiply_6502(u8 a, u8 b) {
    u16 squares = a * a / 2 + b * b / 2 + (a & b & 1);
    temp[0x0D] = a < b ? a : b;
    temp[0x0E] = squares;
    temp[0x0F] = squares >> 8;
    temp[0x10] = multiply(a, b);
    temp[0x11] = b;
    return multiply(a, b);
}

/* X:A = A * X */
ENTRY(f_62_C698, .keeps = A | X | Y | CARRY | ZERO | NEGATIVE) {
    u16 n = multiply_6502(rA, rX);
    rA = n;
    rX = n >> 8;
    NZ(rA);
    fC = 1;
}

/* a shift register with 16 bits, moved 11 times for each number */
static void next_random(void) {
    u16 r = random_seed;
    for (int i = 0; i < 11; i++) r = r << 1 | (~(r >> 15 ^ r >> 1 ^ r) & 1);
    random_seed = r;
}

/* 0 to n - 1; n = 0: any byte */
u8 random_below(u8 n) {
    next_random();
    return n ? multiply(n, (u8)random_seed) >> 8 : (u8)random_seed;
}

ENTRY(f_62_C8DD, .keeps = A | X | Y | CARRY | ZERO | NEGATIVE) {
    u8 n = rA;
    rA = random_below(n);
    if (n) {
        multiply_6502(n, random_seed);
        fC = 1;
    } else {
        temp[0x10] = 0;
        fC = (random_seed >> 8 ^ random_seed >> 1) & 1;     /* some callers add it to the number */
    }
    temp[0x11] = rA;
    NZ(rA);
}
