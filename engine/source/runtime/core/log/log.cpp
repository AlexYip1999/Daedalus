#include "runtime/core/log/log.hpp"

#include <cstdio>

namespace Daedalus::Log
{

namespace
{
// setvbuf 没有配套的 getter，所以这里记的是"我们设置了什么"，
// 而不是"现在实际是什么"。这个区别值得说清楚 —— 一个声称能查询
// 缓冲模式的函数会让人以为它验证了某件事。
bool g_configured = false;
}  // namespace

void ConfigureStdio()
{
    // stderr：无缓冲。这是 C 运行库的默认值，但依赖"默认值恰好是我们
    // 想要的"是脆弱的 —— 有些环境（重定向、某些嵌入式 CRT）会不同。
    // 显式设置，让这个要求留在代码里。
    std::setvbuf(stderr, nullptr, _IONBF, 0);

    g_configured = true;
}

const char* DescribeStdio()
{
    // 说"设置成了什么"，不说"现在是什么" —— 见上面的说明。
    return g_configured ? "stderr=unbuffered (configured)" : "stderr NOT configured";
}

}  // namespace Daedalus::Log
