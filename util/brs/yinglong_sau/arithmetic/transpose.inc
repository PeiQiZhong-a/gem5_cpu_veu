auto bt = reinterpret_cast<int8_t *>(bias);
for (int i = 0; i < 32; ++i)
    for (int j = 0; j < 32; ++j)
        bt[32*j+i] = ((volatile int8_t *)b)[32*i+j];
asm volatile("" ::: "memory");
Matmul_n32_clean(a, bt, out, 32, 32, 32, 2);
