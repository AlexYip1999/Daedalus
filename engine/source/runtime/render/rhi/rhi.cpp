//
// RHI 后端注册入口
//
// 每个后端在自己的 .cpp 里提供 Backend::Register<Name>()，由这里统一调用。
//
#include "runtime/render/rhi/device.hpp"

#include <cstdio>

namespace Daedalus::RHI
{

// 幂等：重复调用是安全的。函数内静态变量的初始化在 C++11 起保证线程安全，
// 所以这里不需要额外加锁。
void InitializeRHI()
{
    static const bool s_registered = []
    {
        // ── 【两个宏都是**构建配置**，不是平台】─────────────────────
        //
        // 这里原来写的是：
        //
        //     #if PLATFORM_WINDOWS        ← D3D12
        //     #if Daedalus_RHI_HAS_VULKAN ← Vulkan
        //
        // **同一个文件里两个维度、两套规则。** 而 CMake 早就为 D3D12
        // 定义了对应的构建宏（`runtime/CMakeLists.txt:69`：
        // Windows 上 `Daedalus_RHI_HAS_D3D12=1`，否则 =0），
        // 只是它**从未被任何 C++ 引用** —— 一个死宏，看起来有开关、
        // 实际没有。（2026-10 架构审计 D11。）
        //
        // 【为什么这在一个"只有 Windows"的项目里也是真问题】
        // `rhi/device.hpp` 那条注释已经把道理写清楚了：平台与构建配置
        // 是两个维度，混在一起会在往 Linux 移植时立刻出问题。而更近的
        // 后果是可测性 —— 只要用的是平台宏，就**无法**配置出一个
        // "在 Windows 上禁掉 D3D12"的构建，于是 Vulkan 单独成立这件事
        // 永远没法在本地验证。
        //
        // 【平台那个维度去哪了】
        // 它没有消失，只是**收敛到 CMake 一处**：那里 `PLATFORM_WINDOWS`
        // 决定 `Daedalus_RHI_HAS_D3D12` 的取值。C++ 只读后者。
        // 这就是"一个概念一处判定"。
#if Daedalus_RHI_HAS_D3D12
        Backend::RegisterD3D12();
#endif

#if Daedalus_RHI_HAS_VULKAN
        Backend::RegisterVulkan();
#endif

        // 【两个都关掉是合法的配置，不是错误】
        // 那时 `LogRegisteredBackends()` 会打印"没有后端"，而任何
        // `Device::Create` 都会失败并说明原因。显式写出来，是为了让
        // "为什么一个后端都没有"有一条能读的诊断，而不是静默跳过。
#if !Daedalus_RHI_HAS_D3D12 && !Daedalus_RHI_HAS_VULKAN
        std::fprintf(stderr,
                     "[RHI] no backend was compiled in (Daedalus_RHI_HAS_D3D12=0, "
                     "Daedalus_RHI_HAS_VULKAN=0). Device::Create will fail for every API.\n");
#endif

        Device::LogRegisteredBackends();
        return true;
    }();
    (void)s_registered;
}

}  // namespace Daedalus::RHI
