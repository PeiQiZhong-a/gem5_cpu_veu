#ifndef __BRS_SAU_SAU_ENDPOINT_HH__
#define __BRS_SAU_SAU_ENDPOINT_HH__

#include "brs/memory/sram_256_protocol.hh"
#include "brs/sau/sau_protocol.hh"

namespace gem5
{
namespace brs
{

struct SauMemoryOutput
{
    Sram256Request request;
    bool crossbarStart = false;
    bool crossbarDone = false;
};

using SauMemoryResponse = Sram256Response;

// gem5 SAU 逐拍模型的 CPU 侧接口约定，已定版。
//
// evaluate*() 提供当前拍的信号，仅以只读方式访问状态。
// clock*() 采样这些信号并推进一个时钟沿。
// reset() 必须取消所有进行中的事务，使下一次 evaluate*() 返回空闲状态。
class SauEndpoint
{
  public:
    virtual ~SauEndpoint() = default;

    virtual void reset() = 0;
    virtual SauResponse evaluate() const = 0;
    virtual void clock(const SauRequest &request) = 0;

    virtual SauMemoryOutput evaluateMemory() const = 0;
    virtual void clockMemory(const SauMemoryResponse &response) = 0;

    // 统一的时钟推进逻辑通过此方法原子地推进一个时钟沿。
    // 若 HC 和 SRAM 路径共享状态，端点应重写此方法。
    // 默认实现与 v1.0 端点源码兼容。
    virtual void clockTick(const SauRequest &request,
                           const SauMemoryResponse &memoryResponse)
    {
        clock(request);
        clockMemory(memoryResponse);
    }
};

} // namespace brs
} // namespace gem5

#endif // __BRS_SAU_SAU_ENDPOINT_HH__
