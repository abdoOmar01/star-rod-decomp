/* Packed graphics, rooms and tables.
 *
 * A command is 3 bits and a length, 5 bits (or, after 111, 3 bits and 10 bits); FF is the end. */
#include "game.h"
#include "funcs.h"

enum { LITERAL, REPEAT, REPEAT_PAIR, COUNT_UP, COPY, COPY_MIRRORED, COPY_BACKWARDS, LONG };

static u8 mirrored(u8 b) {
    u8 m = 0;
    for (int i = 0; i < 8; i++) m = m << 1 | (b >> i & 1);
    return m;
}

/* -> end of the unpacked data */
u16 unpack(u16 from, u16 to) {
    const u16 start = to;
    for (;;) {
        u8 b = rd(from);
        if (b == 0xFF) break;
        from++;
        int command = b >> 5, count = (b & 31) + 1;
        if (command == LONG) {
            command = b >> 2 & 7;
            count = ((b & 3) << 8 | rd(from++)) + 1;
        }
        switch (command) {
        case LITERAL:
            while (count--) wr(to++, rd(from++));
            break;
        case REPEAT:
            for (b = rd(from++); count--;) wr(to++, b);
            break;
        case REPEAT_PAIR:
            for (; count--; to += 2) {
                wr(to, rd(from));
                wr(to + 1, rd(from + 1));
            }
            from += 2;
            break;
        case COUNT_UP:
            for (b = rd(from++); count--;) wr(to++, b++);
            break;
        default: {              /* unpacked data again, address with the high byte first */
            u16 again = start + (rd(from) << 8 | rd(from + 1));
            from += 2;
            while (count--) {
                b = rd(again);
                again += command == COPY_BACKWARDS ? -1 : 1;
                wr(to++, command == COPY_MIRRORED ? mirrored(b) : b);
            }
        }
        }
    }
    return to;
}

/* callers checked: they do not use what is left */
ENTRY(f_62_C43A, .scratch = {ZERO_PAGE_0, 0x01, 0x02, 0x03, 0x04, 0x05, 0x16, 0x17, 0x1A, 0x1B}) {
    target = unpack(source, target);
}
