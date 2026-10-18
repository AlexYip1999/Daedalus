#include "runtime/core/thread/thread.hpp"

#include <cstdio>
#include <utility>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif

namespace Daedalus
{

namespace
{

#if defined(_WIN32)

// ─────────────────────────────────────────────────────────────────────
// 给线程命名（Windows）
//
// 【为什么用 GetProcAddress 而不是直接调 SetThreadDescription】
//
// `SetThreadDescription` 是 Windows 10 1607 才有的 API。直接调它会让
// 这个 .cpp 对 `api-ms-win-core-processthreads-l1-1-4.dll` 产生一个**硬链接
// 依赖** —— 程序在更老的 Windows 上会**直接起不来**，而失败形态是
// "启动时报缺 DLL"，与我们想做的事（在调试器里看到线程名）差得极远。
//
// 动态取地址把代价限制在"这个平台上没有线程名"，而不是"程序不能运行"。
// 这是一个纯粹的诊断功能，不值得为它引入启动期依赖。
using SetThreadDescriptionFn = HRESULT(WINAPI*)(HANDLE, PCWSTR);

SetThreadDescriptionFn ResolveSetThreadDescription()
{
    static SetThreadDescriptionFn s_fn = []
    {
        HMODULE kernel32 = GetModuleHandleW(L"kernel32.dll");
        if (kernel32 == nullptr)
        {
            return static_cast<SetThreadDescriptionFn>(nullptr);
        }
        return reinterpret_cast<SetThreadDescriptionFn>(
            GetProcAddress(kernel32, "SetThreadDescription"));
    }();
    return s_fn;
}

// UTF-8 -> UTF-16。线程名允许非 ASCII（中文线程名在调试器里也看得见），
// 所以不能只做一次逐字节扩展。
std::wstring Widen(const std::string& utf8)
{
    if (utf8.empty())
    {
        return {};
    }
    const int needed = MultiByteToWideChar(
        CP_UTF8, 0, utf8.c_str(), static_cast<int>(utf8.size()), nullptr, 0);
    if (needed <= 0)
    {
        return {};
    }
    std::wstring wide(static_cast<size_t>(needed), L'\0');
    MultiByteToWideChar(
        CP_UTF8, 0, utf8.c_str(), static_cast<int>(utf8.size()), wide.data(), needed);
    return wide;
}

#endif  // _WIN32

}  // namespace

void Thread::NameCurrentThread(const std::string& name)
{
#if defined(_WIN32)
    const SetThreadDescriptionFn set_name = ResolveSetThreadDescription();
    if (set_name == nullptr)
    {
        // 平台不支持 —— 见上面那段。不报错：名字是诊断便利，不是正确性。
        return;
    }
    const std::wstring wide = Widen(name);
    if (!wide.empty())
    {
        // 返回值忽略：这个 API 只在参数非法时失败，而参数由我们构造。
        (void)set_name(GetCurrentThread(), wide.c_str());
    }
#else
    // Linux/macOS 的 pthread_setname_np 签名各不相同（Linux 收 2 个参数，
    // macOS 只收 1 个且只能改自己），而**我们没有非 Windows 的构建在跑**。
    // 与其写一个没验证过的分支，不如留空并说清楚。
    (void)name;
#endif
}

Thread::~Thread()
{
    // 【为什么不自动 join】
    //
    // 自动 join 会把"忘了 join"变成一次静默的等待。而"忘了 join"有时候
    // 是**症状**：你以为那条线程已经结束了，其实它还在跑 —— 自动 join
    // 恰好把这个信息藏起来，代价是主线程无故卡住。
    //
    // 也不能自动 detach：那会让线程在对象销毁后继续访问已经没了的状态。
    //
    // 所以这里**只报告**。`std::thread` 自己的析构会在 joinable 时
    // `std::terminate`，那条信息虽然粗暴但明确 —— 我们在这里先说一句
    // 更有指向性的话，让人知道该去看哪里。
    if (m_thread.joinable())
    {
        std::fprintf(stderr,
                     "[thread] '%s' was destroyed while still running. "
                     "Call Join() before letting the Thread object go out of scope.\n",
                     m_name.empty() ? "<unnamed>" : m_name.c_str());
        std::fflush(stderr);
    }
}

bool Thread::Start(const char* name, Entry entry)
{
    if (m_thread.joinable())
    {
        std::fprintf(stderr,
                     "[thread] Start() called on an already-running Thread ('%s'). "
                     "Join() it first.\n",
                     m_name.c_str());
        return false;
    }
    if (!entry)
    {
        std::fprintf(stderr,
                     "[thread] Start('%s') called with an empty entry\n",
                     name ? name : "<null>");
        return false;
    }

    m_name = (name != nullptr) ? name : "";

    // 【名字在线程内部设，不在外面设】
    //
    // 两个理由：
    //   1. `SetThreadDescription` 需要一个线程句柄。从外面设要先拿到句柄
    //      （`std::thread::native_handle`），而那个句柄的**生命周期规则**
    //      是平台相关的 —— 在自己线程里用 `GetCurrentThread()` 没有这个问题。
    //   2. 从外面设存在一个窗口："线程已经跑起来了，但名字还没设上"。
    //      在自身体内设没有这个窗口。
    //
    // 代价是名字在 `Start()` 返回后**不一定立刻可见**（子线程可能还没被调度）。
    // 对调试用途可以接受 —— 断点停下来的时候它一定已经在跑了。
    const std::string thread_name = m_name;
    m_thread = std::thread(
        [thread_name, entry = std::move(entry)]()
        {
            NameCurrentThread(thread_name);
            entry();
        });
    return true;
}

void Thread::Join()
{
    if (m_thread.joinable())
    {
        m_thread.join();
    }
}

}  // namespace Daedalus
