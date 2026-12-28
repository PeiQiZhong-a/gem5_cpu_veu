#include "brs/sau/sa_pe.hh"

#include <algorithm>

namespace gem5
{
namespace brs
{

void SaPe::reset()
{
    sum = 0;
}

int32_t SaPe::evaluate() const
{
    return sum;
}

void SaPe::clock(const SaPeInput &input)
{
    constexpr int32_t minSum = -(1 << 23);
    constexpr int32_t maxSum = (1 << 23) - 1;

    // 从输出级向输入级依次更新。
    if (input.macClearP3) {
        sum = 0;
    }
    else if (input.macAddEnP3 && input.enP1) {
        sum = std::clamp(sum + stagedProduct, minSum, maxSum);
    }

    stagedProduct = input.shift8HighP2 ? product * 256 : product;

    const int32_t activation =
        input.shift8LowP1 ? static_cast<uint8_t>(input.act) : input.act;
    product = activation * input.wgt;
}

} // namespace brs
} // namespace gem5
