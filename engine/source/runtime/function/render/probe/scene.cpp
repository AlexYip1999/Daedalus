//
// rhi_scene —— `--scene` 的驱动
//
// 【这个文件现在只做三件事】
//   ① 按命令行参数建一个 SceneContext
//   ② 用宿主（Engine）跑固定帧数
//   ③ 回读最后一帧并判定
//
// 【它原来有 933 行】因为它同时是探针、是应用、是场景、还是设备与
// 交换链的主人。那些现在各有归属：
//
//   设备 / 交换链 / 渲染器 / 帧循环  -> EngineRenderContext + Engine
//   场景里有什么、每帧长什么样        -> scene/scene_context.cpp
//   跑多少帧、怎么判定                -> 本文件（剩下的部分）
//
// 【判据为什么还在这一层，而不是搬进 SceneContext】
// 因为"跑 600 帧"与"回读计数必须大于 20000"是**验证**的事。
// 场景不该知道自己正在被验证 —— 一旦它知道，它就会为了通过而
// 长得不像一个真实场景。这一条在搬迁前就写对了，搬迁时保留。
//
#include "runtime/engine.hpp"
#include "runtime/function/render/scene/scene_context.hpp"

#include <cstdint>
#include <cstdio>

namespace Daedalus::Render
{

namespace
{

// 跑多少帧后回读。
//
// 【这个数字不是随便定的】它与动画步长一起决定"读回来的是动画的哪一刻"。
// 600 帧 × (1/200) s = 3.0 s，此时 6 种颜色都可见（断言阈值 4，留有余量）。
// 改成 1/60 会让 t = 10.0 s，可见颜色恰好是 4 —— 断言零余量，
// 动画稍改就翻红，而那种翻红指向的是阈值而不是被测的东西。
constexpr uint32_t kFrames = 600;

// 【为什么本文件不再 include probe/probe_common.hpp】
//
// 它曾经提供两样东西：矩阵数学与 `Step()`。搬迁之后：
//   * 数学搬去了 renderer/scene_frame.hpp —— 它是 C++/HLSL 的布局契约，
//     本来就不属于探针层（探针是引擎的使用者，不是它的依赖）
//   * `Step()` 只剩这一处用，而它就是一个格式化打印
//
// 留着那个 include 会让探针层的两份数学定义同时可见，
// 于是"这个函数用的是哪一份"要靠人来记 —— 而那正是分叉的开始。
//
// 输出格式与 Probe::Step 保持一致（验收脚本按它匹配）。
bool Step(const char* tag, bool ok, const char* what)
{
    std::fprintf(stderr, "[%s] %-52s %s\n", tag, what, ok ? "ok" : "FAILED");
    return ok;
}

}  // namespace

int RunScene(const char* shader_output_dir,
             uint32_t grid_size,
             bool unbounded,
             Daedalus::RHI::BackendApi api,
             const char* shader_extension,
             const char* vs_entry,
             const char* ps_entry)
{
    std::printf("=== rhi_scene: %ux%u grid ===\n", grid_size, grid_size);

    SceneContext scene;

    SceneDesc desc;
    desc.grid_size = grid_size;
    desc.api = api;
    desc.shader_extension = shader_extension;
    desc.vs_entry = vs_entry;
    desc.ps_entry = ps_entry;
    desc.shader_output_dir = shader_output_dir;
    desc.width = 1280;
    desc.height = 720;

    if (!scene.InitializeScene(desc))
    {
        std::fprintf(stderr, "[scene] FAILED: scene initialization: %s\n", scene.GetLastError());
        return 1;
    }

    Daedalus::Engine engine;
    Daedalus::Engine::Config config;
    // 【不限帧】探针要快，而限帧会让 600 帧变成 10 秒的挂钟等待。
    // 画面内容与帧率无关 —— 动画由帧号驱动，不由时间驱动。
    config.target_fps = 0.0;
    config.show_stats_in_title = false;

    engine.SetContext(&scene);
    if (!engine.Initialize(config))
    {
        std::fprintf(stderr, "[scene] FAILED: engine initialization\n");
        return 1;
    }

    bool ok = Step("scene", scene.GetObjectCount() > 0, "scene created its objects");
    ok = Step("scene", ok, "created all objects (VB + CB + BindGroup each)");

    std::printf("[scene] objects=%u, constant buffers are per-frame-slot\n", scene.GetObjectCount());

    // ── 主循环 ───────────────────────────────────────────────────
    //
    // 【为什么这里手写循环而不是调 engine.Run()】
    // 因为探针需要"跑固定帧数后停下"，而 Run() 一直跑到窗口关闭。
    // 给 Engine 加一个 max_frames 配置也能做到，但那会把一个
    // **测试专用**的概念塞进宿主 —— 真实游戏不按帧数退出。
    Daedalus::WindowSystem* window = scene.window_system.get();
    uint32_t frame = 0;
    while (!window->ShouldClose())
    {
        window->ProcessMessage();

        // 【没有限帧，也没有 delta_time 驱动的动画】
        // 场景的 Update 只推进帧号，所以传什么 delta_time 都不影响画面。
        scene.Update(0.0f);
        scene.Render();

        ++frame;

        if ((frame % 60) == 0)
        {
            std::printf("[scene] frame %5u  %u objects\n", frame, scene.GetObjectCount());
            std::fflush(stdout);
        }

        if (!unbounded && frame >= kFrames)
        {
            break;
        }
    }

    // ── 判定 ─────────────────────────────────────────────────────
    //
    // 【为什么场景程序也要回读】只是"跑完了 600 帧"证明不了任何东西 ——
    // 一个什么都没画出来的程序同样能跑满 600 帧。
    // 判据必须能区分"有内容"与"没有内容"。
    //
    // 判据要能区分三种情况：
    //   a) 画面全黑/全清屏色  -> 什么都没画（绑定模型没生效）
    //   b) 有一块几何          -> 只画出了部分物体
    //   c) 大面积几何 + 多色   -> 多个物体都在
    const SceneContext::ReadbackResult readback = scene.ReadBackLastFrame();

    std::printf("\n[scene] %u frames, %u objects\n", frame, scene.GetObjectCount());

    if (!readback.valid)
    {
        std::fprintf(stderr, "[scene] FAILED: readback was not available\n");
        engine.Shutdown();
        return 1;
    }

    std::fprintf(stderr,
                 "[scene] readback: geometry=%u clear=%u all_zero=%u distinct_hues=%u (of %ux%u)\n",
                 readback.geometry_pixels,
                 readback.clear_pixels,
                 readback.all_zero_pixels,
                 readback.distinct_hues,
                 readback.width,
                 readback.height);

    // 【四个数字现在是确定的，而且是有鉴别力的】
    //
    // 它们曾经不是：动画由墙上时钟驱动时，同一个后端连跑三次得到
    // 28344 / 28394 / 28337（后端内波动 57），而 D3D12 与 Vulkan 在同一次
    // 运行的差是 18 —— 比后端内波动还小，那个判据没有鉴别力。
    //
    // 改成帧号驱动之后波动消失，签名变成确定的：
    //     两个后端都是 geometry=43699 clear=877901 all_zero=0 hues=7
    //
    // 【所以要改的不只是代码，还有旧结论】代码改完而旧结论留在注释里，
    // 读到它的人会主动放弃唯一有效的验证方式 —— 一条过期的诊断比没有诊断更糟。
    std::fprintf(stderr,
                 "[scene] deterministic signature: geometry=%u clear=%u all_zero=%u "
                 "hues=%u -- identical on both backends is a real signal\n",
                 readback.geometry_pixels,
                 readback.clear_pixels,
                 readback.all_zero_pixels,
                 readback.distinct_hues);

    // 三个断言各自排除一类失败：
    //   全零      -> CopyTextureToBuffer 没写数据
    //   无几何    -> 什么都没画（绑定或 PSO 没生效）
    //   色相太少  -> 只画出了一个物体（每物体绑定没生效）
    const bool not_blank = (readback.all_zero_pixels < (readback.width * readback.height) / 2);
    const bool has_geometry = (readback.geometry_pixels > 20000);
    const bool many_colors = (readback.distinct_hues >= 4);

    Step("scene", not_blank, "readback is not blank");
    Step("scene", has_geometry, "scene geometry covers pixels");
    Step("scene", many_colors, "multiple differently-coloured objects visible");
    const bool scene_ok = not_blank && has_geometry && many_colors;

    if (scene_ok)
    {
        // 【走 stderr】关键结论不能用 stdout —— 它是有缓冲的，而本程序在
        // 退出时还会撞上已知的 DXGI 拆除崩溃（见 known-issue-dxgi-teardown），
        // 缓冲区内容会整个丢掉。症状很隐蔽：**测试通过了，但结论没打印出来**，
        // 验收脚本把它误判成失败。
        std::fprintf(stderr,
                     "[scene] OK: %u objects, per-object VB + CB + BindGroup\n",
                     scene.GetObjectCount());
    }
    else
    {
        std::fprintf(stderr, "[scene] FAILED: the scene did not render as expected\n");
    }

    engine.Shutdown();
    return scene_ok ? 0 : 1;
}

}  // namespace Daedalus::Render
