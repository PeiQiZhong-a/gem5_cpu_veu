// A and B are packed off-chip. An individual SAU result cannot saturate:
// there are 16 nonzero products, each at most 2*3 in absolute value.
auto partials = reinterpret_cast<int8_t *>(bias);
for (int i = 0; i < 7; ++i)
    for (int j = 0; j < 3; ++j)
        Matmul_n32_clean(a + 1024*i, b + 1024*j,
                         partials + 1024*(3*i+j), 32, 32, 32, 0);
asm volatile("" ::: "memory");
for (int index = 0; index < 1024; ++index) {
    auto p = (volatile int8_t *)partials + index;
    int sum = 0;
    #pragma clang loop unroll(full)
    for (int i = 6; i >= 0; --i) {
        int dot = p[1024*(3*i+2)];
        dot = 7 * dot + p[1024*(3*i+1)];
        dot = 7 * dot + p[1024*(3*i)];
        sum = 5 * sum + dot;
    }
    sum >>= 2;
    ((volatile int16_t *)out)[index] =
        sum > 32767 ? 32767 : sum < -32768 ? -32768 : sum;
}
