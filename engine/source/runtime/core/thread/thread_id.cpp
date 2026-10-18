#include "runtime/core/thread/thread_id.hpp"

#include <atomic>

namespace Daedalus
{

ThreadId ThisThreadId()
{
    // 【为什么是"显式计数器"而不是别的做法】
    //
    // 试过三种，前两种都因为依赖了不该依赖的东西被否掉：
    //
    //   ① `std::thread::id`：它的 `<<` 输出是实现定义的，而且**无法表达
    //      "未设置"** —— 而 0 必须能表达那个状态（见头文件的说明）。
    //
    //   ② `thread_local` 变量的**地址**：看起来最省事，但它依赖
    //      "每条线程拿到的 TLS 地址不同"。MSVC 对常量初始化的 thread_local
    //      走静态 TLS，不同线程的地址是否稳定**没有保证**。
    //      这是一条"通常成立但规范没保证"的假设 —— 正是本项目反复吃亏的
    //      那一类（`ARG_TO_STR` 那次也是：看起来该成立，实际不成立）。
    //
    //   ③ 现在这个：一个全局原子计数器，每条线程第一次调用时领一个号。
    //      **单调、唯一、与 TLS 布局无关**，而且号本身是可读的数字
    //      （调试输出里能看到"线程 3"而不是一串指针）。
    //
    // 【主线程拿到的是 1，不是 0】计数器从 1 开始递增，所以 0 永远保留给
    // "还没有线程领过号 / 从未设置"。这与 `Handle` 里 generation 从 1 开始
    // 是同一条理由。
    static std::atomic<ThreadId> s_next_id{1};

    thread_local const ThreadId s_my_id = s_next_id.fetch_add(1, std::memory_order_relaxed);
    return s_my_id;
}

}  // namespace Daedalus
