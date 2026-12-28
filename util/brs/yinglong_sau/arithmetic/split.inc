// Only the low 16 columns of each 32x32 digit plane carry input.
// Boot DMA zeroes the padded half of every plane and weight matrix.
auto x = reinterpret_cast<volatile int16_t *>(a);
auto digits = reinterpret_cast<int8_t *>(bias);
auto products = digits + 8 * 1024;
for (int i = 0; i < 512; ++i) {
    const int v = x[i];
    const int j = (i >> 4) * 32 + (i & 15);
    #pragma clang loop unroll(full)
    for (int d = 0; d < 8; ++d)
        digits[1024 * d + j] = d == 7 ? v >> 14 : (v >> (2*d)) & 3;
}
asm volatile("" ::: "memory");
for (int d = 0; d < 8; ++d)
    Matmul_n32_clean(digits + 1024*d, b, products + 1024*d, 32, 32, 32, 0);
asm volatile("" ::: "memory");
for (int i = 0; i < 1024; ++i) {
    int sum = 0;
    #pragma clang loop unroll(full)
    for (int d = 7; d >= 0; --d)
        sum = 4*sum + ((volatile int8_t *)products)[1024*d+i];
    sum >>= 2;
    ((volatile int16_t *)out)[i] = sum > 32767 ? 32767 : sum < -32768 ? -32768 : sum;
}
