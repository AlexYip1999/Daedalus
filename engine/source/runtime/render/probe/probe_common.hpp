//
// 探针共用工具
//
// 【2026-09 之后它只剩一件事：步骤报告】
//
// 这里原来还有一整套矩阵数学（`Mat4` + 七个 Make* + `FrameConstants`），
// 与 `renderer/scene_frame.hpp` 的那份**逐字符相同**，而**零调用点** ——
// 两个 include 它的探针（format / render-pass）只用下面的 `Step`。
//
// 它当年留在探针层的理由写在这里："引擎里已经有 GeoMath.hpp，但它没有
// 相机构造，而且探针刻意只用最小依赖"。那句话现在两头都不成立了：
//
//   * `core/math/GeoMath.hpp`（931 行、零调用点）已于 2026-09 删除；
//   * 渲染层的数学合并到了 `renderer/math.hpp` **一份**，
//     `Camera` 也在那里（`renderer/camera.hpp`）。
//
// **一份会分叉的矩阵代码会产生"同一个场景在两个程序里看起来不一样"
// 这种最难查的不一致** —— 这正是当初把它复制到这里的那段注释说的。
// 现在探针层不再有第二份。
//
// 【为什么这个文件还活着】因为 `Step` 仍然被两个探针用，而它是纯输出，
// 与数学无关。
//
#pragma once

#include <cstdio>

namespace Daedalus::Probe
{

// ─────────────────────────────────────────────────────────────────────
// 步骤报告
//
// 【走 stderr 而不是 stdout】stdout 是块缓冲的：程序崩溃时缓冲区内容
// 会全部丢失，表现是"没有任何输出就崩了"。stderr 无缓冲，能看到
// 崩溃前究竟走到哪一步。这个教训来自 known-issue-dxgi-teardown。
// ─────────────────────────────────────────────────────────────────────
inline bool Step(const char* tag, bool ok, const char* what)
{
    std::fprintf(stderr, "[%s] %-52s %s\n", tag, what, ok ? "ok" : "FAILED");
    return ok;
}

}  // namespace Daedalus::Probe
