#include <stddef.h>

enum color { RED = 1, GREEN = 5, BLUE = 9 };

int color_weight(enum color c) {
    switch (c) {
    case RED: return 100;
    case GREEN: return 200;
    case BLUE: return 300;
    }
    return -1;
}

enum color color_after(enum color c) {
    return c == RED ? GREEN : c == GREEN ? BLUE : RED;
}

size_t color_size(void) { return sizeof(enum color); }
