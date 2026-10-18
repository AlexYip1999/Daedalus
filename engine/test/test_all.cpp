//
// test_all.cpp —— `--test-all`：把全部检查跑成**一次**，给一张表和**一个退出码**
//
// ─────────────────────────────────────────────────────────────────────
// 【它解决的问题：不是"文件太多"，而是"13 条命令要背、要编排"】
//
// 合并之前，跑全套的方式是：
//     rhi_probe --contract
//     rhi_probe --thread-probe
//     rhi_probe --affinity-probe [--backend vulkan]
//     rhi_probe --triangle-probe [--backend vulkan]
//     ... 共 13 条，而每条都要记得"它支持哪个后端、要不要窗口"
// 验收脚本里那段循环就是在替人记这些。**记错一个的症状是"那个探针
// 这次没跑"，而它看起来与"跑了并通过"完全一样。**
//
// 【为什么不是"把 247 处断言塞进一个 main"】
// 那是**降级**：失败时失去"是哪个探针、哪一条"的定位，而定位能力
// 正是这些探针存在的理由。所以这里**不改那 11 个探针文件** ——
// 它们的注释是资产（记录着每个缺陷的机理），只加一层编排。
//
// 【为什么每个检查跑在**子进程**里，而不是同进程顺序调用】
// 两个理由，第二个是硬性的：
//   ① 隔离：探针各自 `Device::Create` / `Destroy`，同进程连续跑会让
//      调试层与描述符分配器的状态跨检查累积。
//   ② **一个检查崩了不能带走其余全部**。归属、resize、多线程这几类
//      检查恰恰最可能真崩（threaded + Vulkan + resize 就崩过一次），
//      而同进程调用会让那次崩溃把后面所有检查一起吞掉 —— 于是"崩了"
//      与"没跑"看起来一样。子进程让崩溃变成一个**有名字的 FAIL**。
//
// 【为什么复用 `rhi_probe` 自己作为子进程】
// 因为命令行解析（`kFlagDocs` 那张表）已经是"开关的唯一真源"，
// 再写一套 argv 拼装就是第二份真相。这里只做一件事：把表里的开关拼成
// `rhi_probe <flag> [--backend X]`，spawn，收退出码。子进程的
// stdout/stderr 直接继承 —— 探针的输出仍然原样出现在日志里，
// **合并没有藏起任何证据**。
// ─────────────────────────────────────────────────────────────────────
#include <cstdio>
#include "runtime/render/probe/result_line.hpp"
#include <cstring>
#include <string>
#include <vector>

#if defined(_WIN32)
#include <process.h>  // _spawnvp / _P_WAIT
#else
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#endif

namespace Daedalus::Probe
{

namespace
{

// ── 一个检查 ─────────────────────────────────────────────────────────
//
// `flag` 是 `kFlagDocs` 里的开关拼写。于是"有哪些检查"与"有哪些开关"
// 不会分叉 —— 而分叉正是"漏掉一个检查"的来源（下面有断言盯着）。
struct Check
{
    const char* flag;
    // 是否两个后端各跑一次。`false` 表示它只对 D3D12 有意义
    // （例如 DXIL 那个），或它本来就不看后端（契约/线程原语）。
    bool both_backends;
    // 要不要一个真窗口。写出来是为了让"能不能在无窗口环境跑"成为一个
    // 可读的事实，而不是靠读探针源码去猜。
    bool needs_window;
};

// 【顺序是有意的：从"不需要 GPU 的"到"能崩的"】
//
// 契约与线程原语不需要设备，先跑 —— 于是"这台机器没有 GPU"与"契约坏了"
// 在报告里是两件分得开的事（前者会让后面的成片失败，而前面的仍通过）。
constexpr Check kChecks[] = {
    // ── 不需要 GPU ──────────────────────────────────────────────
    {"--contract", false, false},
    {"--thread-probe", false, false},
    // P5a / D16: the input state machine is pure CPU, so it belongs to this group.
    {"--input-probe", false, false},
    // P4 / D19：glTF 最小子集解析是纯 CPU 的，所以它属于这一组。
    {"--content-probe", false, false},

    // ── 驱动与能力（一次性价值，但它同时是"后端可用"的判据）────
    {"--backend-probe", false, false},
    {"--format-probe", true, false},
    {"--selftest", false, false},

    // ── 需要窗口 ────────────────────────────────────────────────
    {"--swapchain-probe", true, true},
    {"--shader-probe", false, true},
    {"--affinity-probe", true, false},
    {"--suspend-shutdown-probe", false, false},
    {"--render-pass-probe", true, true},

    // ── 单点回归 ────────────────────────────────────────────────
    {"--triangle-probe", true, true},
    {"--cube-probe", true, true},
    {"--texture-probe", true, true},

    // ── 端到端（四组合：两种模式 × 两个后端，由 --scene 自己覆盖）──
    {"--scene", true, true},
    {"--scene-asset-probe", true, true},

    // 哨兵。**它标记表的结尾**，于是上面那个 `sizeof` 算出的长度里
    // 自动把它减掉。忘了保留它会撞上 `static_assert`（一条说清楚的
    // 编译错误），而不是安静地少跑一个检查。
    {nullptr, false, false},
};

// ── 【表长度，以及"哨兵在不在最后"的编译期检查】────────────────────
//
// 第一版用 `while (kChecks[n].flag != nullptr) ++n;` 数条数 —— 那让
// **哨兵的存在与否决定数组长度**，代价是两种坏结果：
//   * 编译期：越界读到非 constexpr 的值 -> `C2131`（一个看不出所以然的错误）
//   * 运行期：越界读恰好遇到 nullptr -> **静默多数或少算一个检查**
//
// 所以改成：长度由**数组本身**决定，哨兵只被用来**断言它确实在最后**。
// 加一个检查时只要在哨兵**之前**插一行，长度自动跟进，而忘了保留哨兵
// 会撞上下面的 `static_assert`（一条说明白了的编译错误）。
constexpr size_t kCheckCount = sizeof(kChecks) / sizeof(kChecks[0]) - 1;
static_assert(kChecks[kCheckCount].flag == nullptr,
              "kChecks must end with the {nullptr, false, false} sentinel -- it marks where the "
              "table ends, so the length above stays right when a check is added.");

// 跑一个子进程，返回它的退出码。`-1` 表示**起不来**（与"跑起来但失败"
// 必须分开：前者是测试台的问题，后者是引擎的问题）。
int RunOne(const char* self, const char* flag, bool vulkan)
{
    std::vector<const char*> argv;
    argv.push_back(self);
    argv.push_back(flag);
    if (vulkan)
    {
        argv.push_back("--backend");
        argv.push_back("vulkan");
    }
    argv.push_back(nullptr);

#if defined(_WIN32)
    const intptr_t rc = _spawnvp(_P_WAIT, argv[0], argv.data());
    if (rc == -1)
    {
        return -1;
    }
    return static_cast<int>(rc);
#else
    pid_t pid = 0;
    const int rc =
        posix_spawnp(&pid, argv[0], nullptr, nullptr, const_cast<char**>(argv.data()), environ);
    if (rc != 0)
    {
        return -1;
    }
    int status = 0;
    waitpid(pid, &status, 0);
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
#endif
}

bool NeedsWindow(const char* flag)
{
    for (size_t i = 0; i < kCheckCount; ++i)
    {
        if (std::strcmp(kChecks[i].flag, flag) == 0)
        {
            return kChecks[i].needs_window;
        }
    }
    return false;
}

}  // namespace

int RunTestAll(const char* self_path, bool include_vulkan, size_t expected_checks)
{
    std::printf("=== test-all: %zu check(s)%s ===\n",
                kCheckCount,
                include_vulkan ? ", Vulkan-capable ones run TWICE (D3D12 + Vulkan)" : ", D3D12 only");

    // ── 【覆盖度断言：这张表必须覆盖开关表里的每一个检查】──────────
    //
    // 【为什么它必须存在，而且放在**最前面**】
    // 合并最大的风险不是"某个检查写错了"，而是**漏掉一个检查** ——
    // 而漏掉与通过看起来完全一样。这里数一遍：本表的条数必须等于
    // `kFlagDocs` 里 `is_check == true` 的条数。
    //
    // 【那个数字是从哪来的】由调用方（`rhi_probe.cpp` 的 `CountChecks()`）
    // **数出来**的，不是手工常量。第一版在 `rhi_probe.cpp` 写了个
    // `constexpr size_t kProbeFlagCount = 13;` —— 那是一份会过期的约定：
    // 加探针时忘了改它，这条断言就永远对得上，于是彻底失效，
    // **而失效的样子是全绿**。
    //
    // 【为什么放在最前面而不是最后】放最后的话，"漏了一个"会在一份
    // 看起来全绿的汇总表之后才被报出来，而那正是最容易读漏的位置。
    // 放最前面，漏掉时**连检查都不开始**。
    if (kCheckCount != expected_checks)
    {
        std::fprintf(stderr,
                     "\n[test-all] COVERAGE MISMATCH: this file's table has %zu check(s), but the "
                     "CLI flag table declares %zu.\n"
                     "           A probe was added or removed without updating kChecks in "
                     "test_all.cpp (or without marking `is_check` in kFlagDocs) -- and a MISSING "
                     "check looks exactly like a PASSING one.\n",
                     kCheckCount,
                     expected_checks);
        return 1;
    }

    struct Result
    {
        const char* flag;
        const char* backend;
        int code;
    };
    std::vector<Result> results;

    for (size_t c = 0; c < kCheckCount; ++c)
    {
        const Check& check = kChecks[c];
        const int runs = (check.both_backends && include_vulkan) ? 2 : 1;
        for (int r = 0; r < runs; ++r)
        {
            const bool vulkan = (r == 1);
            const char* backend = vulkan ? "vulkan" : "d3d12";
            std::printf(
                "\n--- test-all: %s [%s]%s ---\n", check.flag, backend, check.needs_window ? " (needs a window)" : "");
            std::fflush(stdout);

            const int code = RunOne(self_path, check.flag, vulkan);
            results.push_back(Result{check.flag, backend, code});

            if (code == -1)
            {
                std::fprintf(stderr,
                             "[test-all] could not spawn '%s' -- this is a HARNESS problem, not an "
                             "engine one. Check that the executable path is right.\n",
                             self_path);
            }
        }
    }

    // ── 汇总表 ───────────────────────────────────────────────────
    //
    // 【为什么单列一列"需要窗口"】因为在无窗口环境（CI）里那一列会整片
    // 失败，而"整片失败"与"引擎坏了"是两件事。有这一列，读报告的人一眼
    // 能把环境问题与真问题分开。
    std::printf("\n=== test-all summary ===\n");
    std::printf("%-24s %-8s %-14s %s\n", "check", "backend", "needs window", "result");
    size_t failed = 0;
    size_t spawn_failed = 0;
    for (const Result& res : results)
    {
        // 【`exit 2` 单列一类】探针用 2 表示"这个构建里没有它"（例如
        // 无 D3D12 构建里的 `--shader-probe`）。把它混进 FAILED 会让
        // "配置不同"看起来像"坏了"；混进 ok 则会让"没跑"看起来像"通过"。
        const char* verdict = (res.code == 0)   ? "ok"
                              : (res.code == -1) ? "SPAWN FAILED"
                              : (res.code == 2)  ? "not built / skipped"
                                                 : "FAILED";
        if (res.code != 0)
        {
            ++failed;
        }
        if (res.code == -1)
        {
            ++spawn_failed;
        }
        std::printf("%-24s %-8s %-14s %s (exit %d)\n",
                    res.flag,
                    res.backend,
                    NeedsWindow(res.flag) ? "yes" : "no",
                    verdict,
                    res.code);
    }
    std::printf("\ntest-all: %zu run(s), %zu not-ok, %zu could not spawn\n",
                results.size(),
                failed,
                spawn_failed);

    // 【P0-A5：机器可读结果行】`--test-all` 是 CI/验收的入口，它也必须
    // 有一行契约输出 —— 否则上层只能靠解析上面的表格文本。
    Daedalus::Render::Probe::EmitResultLine(
        "test-all",
        failed == 0,
        "runs=%zu failed=%zu spawn_failed=%zu",
        results.size(),
        failed,
        spawn_failed);

    if (failed != 0)
    {
        std::printf("test-all: FAILED\n");
        return 1;
    }
    std::printf("test-all: OK (all %zu checks passed)\n", results.size());
    return 0;
}

}  // namespace Daedalus::Probe
