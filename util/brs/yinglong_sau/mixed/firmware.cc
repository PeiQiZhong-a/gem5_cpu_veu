#include "matmul_n32_v2.hpp"
#include "common/xklnn.h"

extern "C" int main()
{
    auto input = (int8_t *)0x29120000;
    auto w1 = (int8_t *)0x29120400;
    auto residual = (int8_t *)0x29120800;
    auto w2 = (int8_t *)0x29120c00;
    auto golden = (volatile int8_t *)0x29121000;
    auto first = (int8_t *)0x29130000;
    auto added = (int8_t *)0x29140000;
    auto output = (int8_t *)0x29130400;
    auto metrics = (volatile uint32_t *)0x29121400;
    auto status = (volatile uint32_t *)0x4001e004;
    uint32_t start, stop;
    asm volatile("csrw mcountinhibit, zero\n csrr %0, mcycle" : "=r"(start) :: "memory");
    Matmul_n32_clean(input, w1, first, 32, 32, 32, 3);
    __kuiloong_kl_vsetcsr(WRITE_BACK(1) | CLEAR_OB(1) | MODE(CFG_I8), VEUCFG);
    __kuiloong_kl_vsetcsr(0xffffffffu, VEUMASK);
    // VEUVLEN is counted in bits. Each VADD processes 256 INT8 elements.
    for (int i = 0; i < 1024; i += 256) {
        __kuiloong_kl_vsetcsr(256u * 8u, VEUVLEN);
        __kuiloong_kl_vsetcsr((uint32_t)(added + i), VEUWADDR);
        __kuiloong_kl_vadd((uint32_t)(first + i), (uint32_t)(residual + i));
        while (__kuiloong_kl_vgetcsr(VEUSTATUS) & 1u) {}
    }
    Matmul_n32_clean(added, w2, output, 32, 32, 32, 3);
    asm volatile("csrr %0, mcycle" : "=r"(stop) :: "memory");
    metrics[0] = stop - start;
    uint32_t errors = 0;
    for (int i = 0; i < 1024; ++i)
        errors += ((volatile int8_t *)output)[i] != golden[i];
    metrics[1] = errors;
    *status = errors ? 4 : 2;
    for (;;) {}
}
