#include "b.h"
int other(int v) { int r = 0; while (v) { r += v & 1; v >>= 1; } return r + inl(r); }
