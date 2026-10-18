#pragma once
//
// 机器可读的结果行 —— 验收脚本的**契约**，不是给人看的日志
//
// 【为什么需要它】
// `run_m2_acceptance.ps1` 现在用正则去匹配探针打印的**人类可读文本**。
// 那些文本一改（加个逗号、调个宽度），验收就静默失配 —— 而失配的
// 表现与"检查通过"长得一模一样。这是本项目反复记录的"检查在骗人"
// 的又一种形状：**把装饰性的输出当成了契约**。
//
// 【契约（新增检查必须遵守）】
//   * 每个探针退出前打印**恰好一行**，以 `DAEDALUS_RESULT ` 开头；
//   * `schema / check / ok` 必填；`ok` 只能是 1 或 0；
//   * `check` 与 `--help` 表里的开关名一致（去掉 `--` 前缀）；
//   * 值只允许 `[A-Za-z0-9_.:/-]`（不含空格；列表用逗号分隔）；
//   * **被断言的数字必须出现在这一行里** —— 否则验收没有可对比的
//     机器数据（人类可读输出继续保留，但验收只解析这一行）。
//
// 【为什么放在 probe/ 而不是 probe_common.hpp】
// `probe_common.hpp` 带着探针的数学与 `Step`，而 `scene.cpp` 刻意
// 不依赖它（数学已归 renderer 层）。结果行是一个**纯格式约定**，
// 单独一个头文件可以让所有探针（包括不依赖 probe_common 的）
// 共用同一个格式源 —— 格式只有一处，才不会分叉。
//
// 【为什么是 stderr 且立即 flush】
// stdout 是块缓冲的，而本引擎在 teardown 时**历史上会崩**
// （见 docs/known-issue-dxgi-teardown.md）。崩溃时缓冲区整段丢失的
// 表现是"测试通过了，但结果行没打印出来"。stderr 无缓冲，所以
// 结果行走 stderr —— 与所有 `Step()` 的约定一致。
//
#include <cstdarg>
#include <cstdio>

namespace Daedalus::Render::Probe
{

// 打印一行 `DAEDALUS_RESULT schema=1 check=<check> ok=<0|1>[ <fields>]`。
//
// `fields_fmt` 是可选的 printf 格式串（不要以空格开头 —— 函数会补一个）。
// 允许传 nullptr 或空串表示没有附加字段。
inline void EmitResultLine(const char* check, bool ok, const char* fields_fmt, ...)
{
    std::fprintf(stderr, "DAEDALUS_RESULT schema=1 check=%s ok=%d", check, ok ? 1 : 0);

    if (fields_fmt != nullptr && fields_fmt[0] != '\0')
    {
        std::fputc(' ', stderr);
        va_list args;
        va_start(args, fields_fmt);
        std::vfprintf(stderr, fields_fmt, args);
        va_end(args);
    }

    std::fputc('\n', stderr);
    std::fflush(stderr);
}

}  // namespace Daedalus::Render::Probe
