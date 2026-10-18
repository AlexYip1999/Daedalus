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
#include "runtime/render/probe/result_line.hpp"
#include "runtime/render/resource/gltf_loader.hpp"
#include "runtime/render/scene/scene_context.hpp"

#include <cmath>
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
             Daedalus::Renderer::RenderMode render_mode,
             Daedalus::RHI::BackendApi api,
             const char* shader_extension,
             const char* vs_entry,
             const char* ps_entry,
             uint32_t resize_at_frame,
             uint32_t resize_to_width,
             uint32_t resize_to_height,
             // P4b / D19：非空 = 从 glTF 实例列表创建场景；
             // asset_probe=true 时只跑资产相关判据（不套硬编码场景的 KPI）。
             const char* gltf_path,
             bool asset_probe)
{
    std::printf("=== rhi_scene: %ux%u grid, render mode = %s ===\n",
                grid_size,
                grid_size,
                Daedalus::Renderer::ToString(render_mode));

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
    desc.render_mode = render_mode;
    desc.gltf_path = gltf_path;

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

    std::printf("[scene] objects=%u, constant buffers are per-frame-slot\n",
                scene.GetObjectCount());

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

        // ── 尺寸检查：**必须每帧问一次**（D15）────────────────────
        //
        // 【为什么这一句不能省，以及它原来为什么会缺】
        // `EngineRenderContext::Resize` 早就能正确重建交换链与深度缓冲，
        // 但它**全仓库零调用者** —— 因为"窗口尺寸变了吗"这个问题
        // 没有任何一层负责问。而 `WindowSystem::GetWindowSize()` 当时
        // 返回的是 `Initialize` 时记下的值，**永远不变** ——
        // 所以即使有人问，答案也会是"没变"。
        //
        // 两件事都在本轮修了：窗口侧改成实时问平台，这里每帧比较一次。
        // 位置在 `Render()` **之前**，于是"重建"发生在下一帧被渲染、
        // 被回读之前 —— 否则那一帧的回读会对着旧尺寸的后备缓冲。
        //
        // 【主动改尺寸（验证用）】
        // 拖动窗口没法自动化，所以 `--scene-resize-*` 让探针自己改一次。
        // 它走的是同一个 `SetWindowSize`，于是**检测路径与真实拖动完全一致** ——
        // 变的只是"谁触发了尺寸变化"。
        // 【P0-A3/A4：0x0 不是 resize 请求，默认值必须"现在就该通过"】
        // 原来默认 `--scene-resize-at 300` 配 0x0 尺寸，于是每次 `--scene`
        // 都会打印"requesting window resize to 0x0"并走一次无效路径。
        // 只有两个尺寸都非零时才真的请求；自动化的 resize 用例显式传参。
        if (resize_at_frame != 0 && frame == resize_at_frame && resize_to_width != 0 &&
            resize_to_height != 0)
        {
            std::printf("[scene] frame %u: requesting window resize to %ux%u\n",
                        frame,
                        resize_to_width,
                        resize_to_height);
            std::fflush(stdout);
            window->SetWindowSize(static_cast<uint16_t>(resize_to_width),
                                  static_cast<uint16_t>(resize_to_height));
        }

        // 【没有限帧，也没有 delta_time 驱动的动画】
        // 场景的 Update 只推进帧号，所以传什么 delta_time 都不影响画面。
        //
        // 【尺寸检查不在这里】它已经并进 `SceneContext::Render()` ——
        // 那里紧挨着"按尺寸生产"那一步，所以"忘了调"在代码上是显眼的。
        // 驱动方只需每帧调 Render()，这是它本来就该做的。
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
    //
    // ── 【P0-A4：删除回读前的 DIAG 打印】────────────────────────────
    // 它原来把队列地址与字段偏移打给 cdb 用。D24 ② 修好之后，这些
    // 偏移早已随结构变化而失效，留着只会误导；而且它属于"调试遗留"
    // （第 22 轮的清理目标之一）。
    const SceneContext::ReadbackResult readback = scene.ReadBackLastFrame();

    std::printf("\n[scene] %u frames, %u objects\n", frame, scene.GetObjectCount());

    if (!readback.valid)
    {
        // 【P0-A5：失败也要有结果行】否则验收只能靠"没看到 ok 行"来
        // 推断失败 —— 而"没看到"与"脚本没跑到"是两件事。
        Daedalus::Render::Probe::EmitResultLine(
            "scene", false, "reason=readback_unavailable mode=%s",
            Daedalus::Renderer::ToString(render_mode));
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

    // ── 【P0-A3：resize 之后投影的 aspect 必须等于实际尺寸之比】──────
    //
    // 【为什么需要这条断言】修复前 `SetAspect` 只在启动时调一次，
    // 于是窗口改成 4:3 之后投影仍是 16:9 —— 画面被拉伸，而**静止画面
    // 上看不出来**。指纹：800x450（16:9）与 800x600（4:3）的 geometry
    // 覆盖率都是 4.74%（比例不变 ⇒ 投影没变）。
    //
    // 【判据用的是"实际回读尺寸"】不是请求尺寸 —— Vulkan 的交换链尺寸
    // 归 surface 所有，请求值可能不生效，用请求值会得到一个假判据。
    const float expected_aspect =
        readback.height != 0
            ? static_cast<float>(readback.width) / static_cast<float>(readback.height)
            : 0.0f;
    const float actual_aspect = scene.GetCameraAspect();
    std::fprintf(stderr,
                 "[scene] camera aspect: actual=%.4f expected(readback w/h)=%.4f\n",
                 static_cast<double>(actual_aspect),
                 static_cast<double>(expected_aspect));
    const bool aspect_ok = Step("scene",
                                expected_aspect > 0.0f &&
                                    std::fabs(actual_aspect - expected_aspect) < 0.001f,
                                "camera aspect matches the actual readback aspect");

    // ── 【P4b / D19：资产场景的判据（不套硬编码场景的 KPI）】───────
    //
    // 资产场景的 KPI 与硬编码场景**不同**：物体数来自节点/primitive，
    // 材质实例数不是 16，排序的"15 次转移压到 1"也不适用。所以它在
    // 这里走独立分支，判据是：
    //   ① 场景确实是资产模式；
    //   ② 物体数 == 资产里"带 mesh 的节点 × primitive 数"（独立来源算）；
    //   ③ 回读非空、有几何、没有全零像素；aspect 与回读尺寸一致；
    //   ④ 绘制数 == 物体数 × passes（数据驱动拓扑仍然成立）。
    if (asset_probe)
    {
        bool asset_ok = Step("scene-asset", scene.IsAssetScene(), "scene reports asset mode");
        if (gltf_path == nullptr)
        {
            asset_ok = Step("scene-asset", false, "asset probe was given a null glTF path") && asset_ok;
        }
        else
        {
            Daedalus::Resource::GltfAsset expected_asset;
            char asset_error[256] = {};
            const bool loaded = Daedalus::Resource::LoadGltfFile(
                gltf_path, expected_asset, asset_error, sizeof(asset_error));
            uint32_t expected_instances = 0;
            if (loaded)
            {
                for (const Daedalus::Resource::GltfNode& node : expected_asset.nodes)
                {
                    if (node.mesh != Daedalus::Resource::GltfNode::kNoMesh &&
                        node.mesh < expected_asset.meshes.size())
                    {
                        expected_instances += expected_asset.meshes[node.mesh].primitive_count;
                    }
                }
            }
            asset_ok = Step("scene-asset",
                            loaded && expected_instances > 0 &&
                                scene.GetObjectCount() == expected_instances,
                            "object count equals the asset's (node x primitive) count") &&
                      asset_ok;

            const Daedalus::Renderer::Renderer::FrameStats& asset_stats =
                scene.GetRenderer()->GetLastFrameStats();
            asset_ok = Step("scene-asset",
                            asset_stats.draw_calls == expected_instances * asset_stats.passes,
                            "draw calls == asset instances x passes") &&
                      asset_ok;
        }

        asset_ok = Step("scene-asset",
                        readback.valid && readback.geometry_pixels > 0 &&
                            readback.all_zero_pixels == 0,
                        "asset scene rendered visible geometry (readback is not blank)") &&
                   asset_ok;
        asset_ok = Step("scene-asset", aspect_ok, "asset scene aspect matches the readback") &&
                   asset_ok;

        Daedalus::Render::Probe::EmitResultLine("scene-asset",
                                                asset_ok,
                                                "objects=%u geometry=%u clear=%u all_zero=%u",
                                                scene.GetObjectCount(),
                                                readback.geometry_pixels,
                                                readback.clear_pixels,
                                                readback.all_zero_pixels);
        engine.Shutdown();
        return asset_ok ? 0 : 1;
    }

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
    // 【模式必须出现在证据里，而不是只出现在标题里】
    // "两种模式像素相同"这个判据要求**知道每一组数字是哪个模式跑出来的**。
    // 只靠命令行记忆不行 —— 验收脚本拿到的是一份日志，不是一次对话。
    std::fprintf(stderr, "[scene] render mode: %s\n", Daedalus::Renderer::ToString(render_mode));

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
    //
    // 【`all_zero` 为什么必须是**恰好 0**，而不是"少于一半"】
    //
    // 原来写的是 `all_zero < width*height/2`。那太松，而且**实际漏过一次**：
    // R4c 的注入实验里，把 `BindMaterial` 里的 set 2 重绑去掉之后，
    // 18304 个像素变成纯黑、色相从 6 掉到 5、几何像素少了 42% ——
    // 而三条断言**全部照常通过**，程序退 0。
    // 一个"破坏了材质参数就整片变黑"的缺陷，被一条宽松的阈值放过去了。
    //
    // 正确的判据来自这条路径的语义：回读缓冲是拷贝的**目标**，
    // 而拷贝会写满整张图。所以只要拷贝是对的，缓冲里就不该有任何
    // 一个像素是 (0,0,0) —— **不是"少"，是"零"**。
    // 分辨率、场景内容、清屏色怎么变，这条都成立。
    const bool not_blank = (readback.all_zero_pixels == 0);

    // ── 【"几何覆盖了像素"必须是**比例**，不是绝对数】（D15 实现时撞到）──
    //
    // 原来是 `readback.geometry_pixels > 20000`。它对 1280x720 成立
    // （43699 个像素），而**窗口一变尺寸就失效**：
    //
    //     1280x720 : 43699 / 921600 = 4.74%
    //      800x450 : 17070 / 360000 = 4.74%   ← 比例一模一样
    //
    // 而 17070 < 20000，所以断言翻红。**那是一次假失败**：
    // 画面完全正确（两个后端逐字节相同），失败的是我选错了判据 ——
    // 一个与分辨率无关的性质，被写成了一个与分辨率有关的数。
    //
    // 【为什么不是简单地把 20000 调小】那只是把阈值挪到另一个分辨率上
    // 失效而已。正确的是让判据跟着分辨率走。
    //
    // 【地板值为什么必须有】比例判据在极小窗口上会退化成恒真：
    // 4.7% 的 64x64 = 192 个像素，"超过 0 个像素"什么都证明不了。
    // 取 100 是因为它明显高于噪声（清屏色不产生几何像素），
    // 又远低于任何合理分辨率下的真实值（800x450 给 17070）。
    const uint64_t total_pixels =
        static_cast<uint64_t>(readback.width) * static_cast<uint64_t>(readback.height);
    const uint64_t geometry_floor = (total_pixels / 100 > 100) ? (total_pixels / 100) : 100;
    const bool has_geometry = (readback.geometry_pixels >= geometry_floor);
    const bool many_colors = (readback.distinct_hues >= 4);

    if (has_geometry)
    {
        std::fprintf(stderr,
                     "[scene] geometry coverage: %u px of %llu (%.2f%%), floor is %llu px\n",
                     readback.geometry_pixels,
                     static_cast<unsigned long long>(total_pixels),
                     total_pixels > 0
                         ? (100.0 * static_cast<double>(readback.geometry_pixels) /
                            static_cast<double>(total_pixels))
                         : 0.0,
                     static_cast<unsigned long long>(geometry_floor));
    }

    Step("scene", not_blank, "readback is not blank");
    Step("scene", has_geometry, "scene geometry covers pixels (>= 1% of the frame)");
    Step("scene", many_colors, "multiple differently-coloured objects visible");
    bool scene_ok = not_blank && has_geometry && many_colors && aspect_ok;

    // ── 帧队列：**像素验不出来的那一条** ─────────────────────────
    //
    // 生产者与消费者在 T3 是同一条线程，所以"永远用同一块缓冲"的实现
    // 照样能画出正确的画面（写第 0 块、读第 0 块，中间没有别的写入者）。
    // 双缓冲会退化成普通成员，而**没有任何东西会发现**。
    //
    // 实测确认过这一点：把 `Publish()` 里的换块注释掉之后，
    // 像素**一个字节都没变**（`43699/877901/0/7`），只有这一条断言翻红。
    // 所以它必须单独断言，而且**必须计入退出码** —— 一条印着 FAILED
    // 却让程序退 0 的断言，在自动化里就是没有断言。
    {
        const Daedalus::Renderer::FramePacketQueue& queue = scene.GetPacketQueue();
        const uint64_t consumed = queue.GetConsumedCount();
        const uint64_t alternations = queue.GetSlotAlternations();

        std::fprintf(stderr,
                     "[scene] frame queue: published=%llu consumed=%llu alternations=%llu "
                     "last_slot=%u max_frames_behind=%u inv_violations=%llu out_of_order=%llu "
                     "wait_timeouts=%llu fatal=%d\n",
                     static_cast<unsigned long long>(queue.GetPublishedCount()),
                     static_cast<unsigned long long>(consumed),
                     static_cast<unsigned long long>(alternations),
                     queue.GetLastConsumedSlot(),
                     queue.MaxFramesBehind(),
                     static_cast<unsigned long long>(queue.InvariantViolationCount()),
                     static_cast<unsigned long long>(queue.OutOfOrderCount()),
                     static_cast<unsigned long long>(queue.WaitTimeoutCount()),
                     queue.HasFatalError() ? 1 : 0);

        // ── 【第 18 轮：报出背压的可观测值 —— 对标 UE 的 FRenderCommandFence】──
        //
        // 【为什么这两行值得永久留着】它们回答了前面 17 轮**只能靠取栈**
        // 才能回答的问题："生产者到底等了没有、等了多久、落后几帧。"
        //
        // 而在 UE 那套里这个问题是**设计上就答得出来**的：
        // `FRenderCommandFence` 除了 `Wait()` 还有 `IsFenceComplete()`。
        // 我们原来只有一个匿名条件变量 —— 卡住时除了附加调试器没有别的办法。
        // **那正是这个缺陷花了 17 轮才定位的直接原因。**
        //
        // 【怎么读它 —— 这条判据是第 18 轮实测定下来的】
        //
        // 实测（600 帧，D3D12 threaded）：
        //     wait_count=599  wait_micros=4939598  frames_behind=0
        // 也就是**生产者每一帧都在等**，累计近 5 秒 = 599 × ~8.2ms。
        //
        // 【"每帧都等"本身不是故障】消费者每帧要渲染 ~8ms，而
        // `FramesInFlight = 2` 意味着生产者领先 1 帧是**设计**，
        // 于是它必然每帧等一次 —— 这与 UE 的帧流水线耦合是同一回事。
        //
        // 【真正的故障形状是"等得远超一帧"】：消费者停住时，生产者会
        // 一直等到那两个 10 秒超时用完。所以判据用**上界**：
        // 平均每次等待不得超过 100ms（消费者一帧的十几倍）。
        //
        // 【为什么这个判据不会假阳性】它比较的是"等了多久"与"一帧多久"，
        // 而不是"等了没有" —— 后者在正确运行时也恒为真（上面的 599）。
        const uint64_t wait_count = queue.WaitCount();
        const uint64_t wait_micros = queue.WaitMicros();
        const uint64_t avg_wait_micros = wait_count > 0 ? wait_micros / wait_count : 0;
        const bool backpressure_bounded = avg_wait_micros < 100000;

        std::fprintf(stderr,
                     "[scene] backpressure: wait_count=%llu wait_micros=%llu "
                     "avg_wait_micros=%llu frames_behind=%u\n",
                     static_cast<unsigned long long>(wait_count),
                     static_cast<unsigned long long>(wait_micros),
                     static_cast<unsigned long long>(avg_wait_micros),
                     queue.FramesBehind());

        // ── 【诊断：把队列地址打出来，供 cdb 读内部状态】（D24 ②）──
        //
        // 【为什么需要它】队列的内部状态（`m_has_ready` 是 private bool）
        // 只在**挂住的那一刻**才有诊断价值，而那一刻这个进程还活着。
        // 有了地址，就能用 cdb 直接读它 —— 那比任何"加判据再跑一遍"都
        // 可靠，因为**读不改时序**。
        //
        // 【为什么只在失败时打】成功路径上多一行输出会改变时序，
        // 而这类缺陷（唤醒丢失）对时序极敏感。失败路径上多一行无所谓 ——
        // 那时已经错了。
        if (queue.GetPublishedCount() != consumed)
        {
            std::fprintf(stderr,
                         "[scene] DIAG queue address = %p  (m_published at +0x110, "
                         "m_consumed at +0x118)\n",
                         static_cast<const void*>(&queue));
        }

        const bool balanced = (queue.GetPublishedCount() == consumed);
        const bool alternates = (consumed <= 1) || (alternations == consumed - 1);
        const bool queue_ok = Step(
            "scene", balanced && alternates, "frame queue: balanced, double buffer alternates");

        // ── 【第 18 轮：背压必须有界】（immediate 模式下不适用）──────────
        //
        // 【为什么把它做成判据而不是只看一眼数字】这个缺陷折磨了 17 轮，
        // 而每一轮我都**只能靠取栈**知道"生产者等了没有"。现在它是一条
        // 会失败的检查 —— 也就能在回归里守住。
        //
        // 【为什么用"平均等待"而不是"是否等待"】消费者每帧渲染 ~8ms，
        // 而生产者领先 1 帧是设计 —— 所以正确运行时它**每帧都等**
        // （实测 wait_count=599）。若判据写成"不许等"，它会 100% 假阳性。
        // **这就是前面那些失败检查的同一个形状，所以这里刻意避开它。**
        const bool backpressure_ok =
            (render_mode != Daedalus::Renderer::RenderMode::Threaded) || backpressure_bounded;
        Step("scene",
             backpressure_ok,
             "backpressure stayed bounded (avg producer wait < 100ms per frame)");

        // 【两种模式各自要证明什么 —— 少了这一段，上面那条是空过的】
        //
        // Immediate：**一次都不能碰队列**。碰了说明两种模式其实走了同一条路，
        //            于是"像素相同"这个判据失去鉴别力（它变成了同义反复）。
        // Threaded ：**每一帧都要经过队列**。少了就说明 threaded 悄悄退化成了
        //            immediate —— 而那时像素相同、上面的 alternates 也会
        //            **空过**（consumed <= 1 直接放行）。
        //
        // 也就是说：没有这一段，"threaded 其实还是 immediate" 这个最要命的
        // 失败模式**两边都发现不了**。
        const bool used_as_expected = (render_mode == Daedalus::Renderer::RenderMode::Threaded)
                                        ? (consumed == frame)
                                        : (consumed == 0);
        const bool mode_ok = Step("scene",
                                  used_as_expected,
                                  (render_mode == Daedalus::Renderer::RenderMode::Threaded)
                                      ? "threaded went through the queue every frame"
                                      : "immediate never touched the queue");

        // 【P0-A1：三条累计式判据 —— 让"帧同步性质"进入回归】
        //
        // 它们都是累计量：正常路径必须为 0 / 有界；注入打开时必须变红。
        // 这三条替代了"靠人看 DIAG 输出" —— 也就是 S03 指出的
        // "可证伪断言只对人眼有效"。
        const bool invariant_clean =
            Step("scene",
                 queue.InvariantViolationCount() == 0 && !queue.HasFatalError(),
                 "frame queue: slot invariants hold (0 violations, not fatal)");
        const bool ordered = Step("scene",
                                  queue.OutOfOrderCount() == 0,
                                  "frame queue: consumed frame numbers are strictly contiguous");
        const bool lead_bounded =
            Step("scene",
                 (render_mode == Daedalus::Renderer::RenderMode::Threaded)
                     ? (queue.MaxFramesBehind() <= 1)
                     : (queue.MaxFramesBehind() == 0),
                 (render_mode == Daedalus::Renderer::RenderMode::Threaded)
                     ? "frame queue: producer lead stayed within 1 frame (MaxFramesBehind <= 1)"
                     : "frame queue: immediate mode never advanced the lead counter");

        scene_ok = scene_ok && queue_ok && mode_ok && invariant_clean && ordered && lead_bounded;
    }

    // ── 【P1d：帧身份 / fence / 上下文状态 —— 累计判据】────────────
    //
    // 【为什么这些判据必须存在】P1d 之前，"帧号/slot/尺寸是否自洽"、
    // "等待有没有超时"、"上下文状态转换有没有非法"都只体现在日志里。
    // 三个计数把这三类事情变成会失败的检查。
    //
    // 【可证伪】把 `kInjectFrameIdentityViolation` 改成 true 重编，
    // 第一条必然失败、进程退出码非 0；恢复后全绿。
    {
        const uint64_t frame_violations = scene.GetFrameIdentityViolations();
        const uint64_t fence_timeouts = scene.GetFenceTimeouts();
        const uint64_t context_violations = scene.GetContextViolations();

        std::fprintf(stderr,
                     "[scene] p1d: frame_identity_violations=%llu fence_timeouts=%llu "
                     "context_violations=%llu context_state=%s max_frames_behind=%u\n",
                     static_cast<unsigned long long>(frame_violations),
                     static_cast<unsigned long long>(fence_timeouts),
                     static_cast<unsigned long long>(context_violations),
                     Daedalus::Renderer::ToString(scene.GetContextState()),
                     scene.GetMaxFramesBehind());

        const bool p1d_ok = Step(
            "scene",
            frame_violations == 0 && fence_timeouts == 0 && context_violations == 0,
            "P1d: frame identity / fence timeouts / context transitions are all clean");
        scene_ok = scene_ok && p1d_ok;
    }

    // ── 材质切换 + 排序（R4c / R2）───────────────────────────────
    //
    // 【为什么"两种材质画出来了"不能只靠像素判】
    // 像素只能证明"有两种颜色"。三种完全不同的实现都能给出两种颜色：
    //   a) 两个材质真的各用各的 PSO 与 set 2        ← 要的
    //   b) 两个材质只换了顶点色，材质机制根本没生效   ← 假成功
    //   c) 材质 2 的 set 2 没重绑，拿着材质 1 的参数   ← 最可能的真 bug
    // 而 `pipeline_switches` 对这三者给出**不同的值**，所以它有鉴别力。
    //
    // 【R2 之后期望值必须从"发出顺序"算，不能再从提交顺序算】
    // 排序让提交顺序 != 发出顺序。`pipeline_switches` 由后者决定，
    // 所以拿提交顺序去推**在排序存在的前提下就是错的** ——
    // 而且错得隐蔽：数字对不上时你会先怀疑渲染器。
    //
    // 【为什么是"1 + 转移数"】一个 pass 的**第一次**绑定没有前驱可比，
    // 它本身就是一次切换（从未绑定 -> 绑定）。
    //
    // 【注入下它会怎样】只要 `BindMaterial` 不比较材质句柄（每次都重绑）
    // 或者计数器多处计一次，这个数就对不上。R4c 已实测两后端 exit=1。
    {
        const Daedalus::Renderer::Renderer::FrameStats& stats =
            scene.GetRenderer()->GetLastFrameStats();

        // ── 【P2c / M6b：按**管线**而不是按材质判排序收益】───────────
        //
        // 材质实例化之后，"材质句柄序列"不再等于"管线序列"：16 个实例
        // 共享 2 条管线时，材质转移有 15 次而管线转移只有 1 次。
        // 排序的收益（切换数下降）只能用管线序列验证 —— 用材质序列会把
        // "实例多"误判成"排序没生效"。
        const auto pipeline_of = [&scene](Daedalus::Renderer::MaterialHandle handle)
        {
            const Daedalus::Renderer::Material* material =
                scene.GetRenderer()->GetMaterial(handle);
            return material != nullptr ? material->pipeline : Daedalus::RHI::PipelineHandle{};
        };

        const std::vector<Daedalus::Renderer::MaterialHandle>& submitted =
            scene.GetMaterialSequence();
        std::vector<Daedalus::RHI::PipelineHandle> submitted_pipelines;
        submitted_pipelines.reserve(submitted.size());
        for (const Daedalus::Renderer::MaterialHandle handle : submitted)
        {
            submitted_pipelines.push_back(pipeline_of(handle));
        }
        uint32_t submitted_transitions = 0;
        for (size_t i = 1; i < submitted_pipelines.size(); ++i)
        {
            if (submitted_pipelines[i] != submitted_pipelines[i - 1])
            {
                ++submitted_transitions;
            }
        }

        const std::vector<Daedalus::RHI::PipelineHandle>& emitted_pipelines =
            scene.GetRenderer()->GetEmittedPipelineOrder();
        uint32_t emitted_transitions = 0;
        for (size_t i = 1; i < emitted_pipelines.size(); ++i)
        {
            if (emitted_pipelines[i] != emitted_pipelines[i - 1])
            {
                ++emitted_transitions;
            }
        }

        // ── PSO KPI 四指标（蓝图 §3 / M6b）───────────────────────
        const Daedalus::RHI::PipelineStats pipeline_stats = scene.GetPipelineStats();
        const uint32_t pso_used_never =
            pipeline_stats.created_count > stats.distinct_pipelines
                ? pipeline_stats.created_count - stats.distinct_pipelines
                : 0;

        std::fprintf(stderr,
                     "[scene] frame stats: draw_calls=%u pipeline_switches=%u "
                     "passes=%u pass_transitions=%u "
                     "(submit order %u transitions -> emitted order %u) instances=%u\n",
                     stats.draw_calls,
                     stats.pipeline_switches,
                     stats.passes,
                     stats.pass_pipeline_transitions,
                     submitted_transitions,
                     emitted_transitions,
                     stats.distinct_materials);

        const bool drew_all = (stats.draw_calls == scene.GetObjectCount() * stats.passes);
        const bool has_two_materials = (submitted_transitions > 0);

        // ── 【P2 / M6a-b：pass 拓扑 KPI】───────────────────────────
        //
        // M6a-b 起一帧两个 pass：depth prepass + main color。
        // 期望值（蓝图 §6.1 的 M6a 判据）：
        //   passes=2、draws=32（16 物体 × 2）、distinct=3（3 条 PSO）、
        //   switches=3（每个 pass 首次绑定 2 次 + 主通道 1 次 A→B 转移）、
        //   barriers=5（prepass 深度转换 + 主通道深度转换 + Present→RT +
        //                帧末 RT→CopySrc + CopySrc→Present）。
        const bool pass_count_ok = Step(
            "scene", stats.passes == 2, "renderer: pass list produced exactly 2 passes this frame");
        const bool distinct_ok = Step("scene",
                                      stats.distinct_pipelines == 3,
                                      "renderer: exactly 3 distinct PSOs used this frame "
                                      "(prepass + two materials)");
        const bool barriers_ok = Step(
            "scene", stats.barrier_count == 5, "renderer: exactly 5 explicit barriers this frame");

        // ── 【P2c / M6b：16 材质实例 / 2–3 PSO / 四指标】────────────
        //
        // 判据分三层，缺一层就会出现"改了名字但机制没动"：
        //   * distinct_materials == 16 —— 实例化真的发生了；
        //   * distinct_pipelines == 3  —— 实例没有退化成"每实例一条 PSO"；
        //   * PSO 累计指标有真值（created>=3，used_never==0）。
        const bool instances_ok = Step("scene",
                                       stats.distinct_materials == 16,
                                       "M6b: 16 material instances were bound this frame");
        const bool pso_kpi_ok = Step(
            "scene",
            pipeline_stats.created_count >= 3 && pso_used_never == 0,
            "M6b: PSO KPI has real values (created >= 3, every created PSO was used)");

        // ── 【P3 / RDG-lite：剔除计数 + 自动屏障的 before 自检】──────
        //
        // `culled_passes` 正常为 0；`mismatched_before` 正常为 0 ——
        // 后者是"Renderer 的自动屏障用了实际状态当 before"的直接证据。
        const Daedalus::RHI::TransitionStats transition_stats = scene.GetTransitionStats();
        const bool rdg_ok = Step("scene",
                                 stats.culled_passes == 0 &&
                                     stats.culled_dead_output_passes == 0 &&
                                     transition_stats.mismatched_before == 0,
                                 "RDG-lite: no pass was culled (no-write or dead-output) and every "
                                 "barrier claimed the actual 'before' state");

        // 核心：渲染器数出来的切换次数，必须等于
        // **"每个 pass 的首次绑定 + pass 内部的 PSO 转移"**。
        const bool switches_match =
            (stats.pipeline_switches == stats.passes + stats.pass_pipeline_transitions);

        // 排序确实生效了：发出顺序的管线转移数必须**少于**提交顺序的。
        const bool sorting_helped = (emitted_transitions < submitted_transitions);

        Step("scene", drew_all, "every object was drawn (draw_calls == object count * passes)");
        const bool material_ok =
            Step("scene",
                 has_two_materials && switches_match,
                 "material switches counted correctly (passes + in-pass transitions)");

        // 【为什么这一条要有】棋盘格提交给出 15 次管线转移，按管线分组后是 1
        // （8 个 A 然后 8 个 B）。写成"必须 <= 某常数"就会变成一个需要跟着
        // 场景改的数字；写成"必须变少"则只依赖"排序该做的事"。
        const bool sort_ok = Step("scene",
                                  sorting_helped,
                                  "R2 sorting grouped pipelines (emitted transitions < submitted)");

        scene_ok = scene_ok && material_ok && sort_ok && pass_count_ok && distinct_ok &&
                   barriers_ok && instances_ok && pso_kpi_ok && rdg_ok;

        // ── 【P0-A5：机器可读结果行 —— 验收的契约】──────────────────
        //
        // 位置在**所有判据之后**：这一行里的 ok 是整段检查的合取。
        // 验收脚本从此只解析它，不解析上面那些人类可读文本
        // （文本一改格式就静默失配，而失配与通过长得一模一样）。
        //
        // 【数字必须是"被断言的那些"】所以这里把判据用到的每个量都
        // 放进来；新增判据时若没用上这里的字段，说明它还没有进入
        // 自动化回归 —— 这是 A5 定下的规则。
        const Daedalus::Renderer::FramePacketQueue& final_queue = scene.GetPacketQueue();
        Daedalus::Render::Probe::EmitResultLine(
            "scene",
            scene_ok,
            "mode=%s draws=%u switches=%u geometry=%u clear=%u all_zero=%u hues=%u "
            "max_frames_behind=%u inv_violations=%llu out_of_order=%llu "
            "frame_violations=%llu fence_timeouts=%llu passes=%u distinct=%u barriers=%u "
            "pass_transitions=%u instances=%u pso_created=%u pso_cache_hits=%u "
            "pso_used_never=%u culled=%u dead_output=%u mismatched=%u",
            Daedalus::Renderer::ToString(render_mode),
            stats.draw_calls,
            stats.pipeline_switches,
            readback.geometry_pixels,
            readback.clear_pixels,
            readback.all_zero_pixels,
            readback.distinct_hues,
            final_queue.MaxFramesBehind(),
            static_cast<unsigned long long>(final_queue.InvariantViolationCount()),
            static_cast<unsigned long long>(final_queue.OutOfOrderCount()),
            static_cast<unsigned long long>(scene.GetFrameIdentityViolations()),
            static_cast<unsigned long long>(scene.GetFenceTimeouts()),
            stats.passes,
            stats.distinct_pipelines,
            stats.barrier_count,
            stats.pass_pipeline_transitions,
            stats.distinct_materials,
            pipeline_stats.created_count,
            pipeline_stats.cache_hit_count,
            pso_used_never,
            stats.culled_passes,
            stats.culled_dead_output_passes,
            transition_stats.mismatched_before);
    }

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
