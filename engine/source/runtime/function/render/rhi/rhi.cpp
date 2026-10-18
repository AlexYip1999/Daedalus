//
// RHI 后端注册入口
//
// 每个后端在自己的 .cpp 里提供 Backend::Register<Name>()，由这里统一调用。
//
#include "runtime/function/render/rhi/device.hpp"

namespace Daedalus::RHI
{

// 幂等：重复调用是安全的。函数内静态变量的初始化在 C++11 起保证线程安全，
// 所以这里不需要额外加锁。
void InitializeRHI()
{
    static const bool s_registered = []
    {
#if PLATFORM_WINDOWS
        Backend::RegisterD3D12();
#endif

#if Daedalus_RHI_HAS_VULKAN
        Backend::RegisterVulkan();
#endif

        Device::LogRegisteredBackends();
        return true;
    }();
    (void)s_registered;
}

}  // namespace Daedalus::RHI
