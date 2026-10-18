// 纹理格式的每像素字节数 —— 往返探针
//
// 【这个文件存在的理由：一次"五张表合成一张"的重构必须被验证】
//
// 重构之前，全项目有**五份**独立的"TextureFormat -> 每像素字节数"实现：
//
//   d3d12_device.cpp        （纹理上传的行距）    三元表达式串 + `: 4u` 兜底
//   d3d12_command_list.cpp  （回读的行距）        手写 switch，缺两种格式
//   vulkan_buffer.cpp       （回读的行距）        手抄表，缺 R32G32B32_FLOAT
//   vulkan_upload.cpp       （纹理上传）          手抄表，缺 R16G16_FLOAT
//   vulkan_command_list.cpp （回读的行距）        **只有 default 的 switch，恒为 4**
//
// 而公共层早就有 `GetFormatByteSize`，覆盖每一个枚举值，**零调用点**。
//
// 【为什么已有的探针一个都抓不到】
// 因为它们全都用 4 字节/像素的格式（B8G8R8A8 / R8G8B8A8）。
// 五张表里那张"恒为 4"的在 4 字节格式上**恰好是对的** ——
// 这正是"所有测试都通过但它就是错的"。
//
// 【所以本探针的全部设计都围绕一件事：用非 4 字节的格式】
// R8_UNORM(1)、R16_FLOAT(2)、R32G32B32A32_FLOAT(16)，没有一个等于 4。
// 任何一处按 4 字节算行距，读回来的字节就会整体错位。
//
// 【为什么期望的字节数写死在下面，而不是调 GetFormatByteSize 算】
// 因为那样就变成"拿被测函数验证被测函数"。1/2/16 是算术事实
// （8 位、16 位浮点、4×32 位浮点），写在表里才构成一条独立判据。
// 表里同时断言 GetFormatByteSize 必须同意这些字面值 ——
// 于是它既验证那张共用的表，又验证各个调用点。
//
#include "runtime/render/probe/probe_common.hpp"

#include "runtime/render/rhi/command_list.hpp"
#include "runtime/render/rhi/device.hpp"
#include "runtime/window/glfw_window.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <vector>

namespace
{
int g_step_failures = 0;

bool Step(bool ok, const char* what)
{
    if (!ok)
    {
        ++g_step_failures;
    }
    std::fprintf(stderr, "[format-probe] %-58s %s\n", what, ok ? "ok" : "FAILED");
    return ok;
}

// 【每像素字节数写死在这里，不从 GetFormatByteSize 取】
// 见文件头：这是本探针保持独立性的关键。
//
// 【为什么高度是 8】只有多行才能暴露"行距算错"——单行的话，
// 一个错的行距也只是把整块数据平移，第 0 行仍可能对上。
//
// 【为什么宽度是 128 而不是随便取个小值】这一条是实测出来的：
// D3D12 的行距要向上对齐到 256，宽度太小的话**错的和对的会对齐到同一个值**。
// 例如 R16_FLOAT（正确 2 字节/像素）宽度 32：
//     正确 32*2 =  64 -> 对齐 256
//     错误 32*4 = 128 -> 对齐 256      <-- 一模一样，判据失效
// 宽度 128 之后：
//     正确 128*2 = 256 -> 256
//     错误 128*4 = 512 -> 512          <-- 分得开了
// **一个判据能不能区分对错，取决于输入选得够不够狠。**
constexpr uint32_t kWidth = 128;
constexpr uint32_t kHeight = 8;

struct FormatCase
{
    Daedalus::RHI::TextureFormat format;
    uint32_t expected_bytes_per_pixel;
    const char* name;
};

const FormatCase kCases[] = {
    {Daedalus::RHI::TextureFormat::R8_UNORM, 1, "R8_UNORM"},
    {Daedalus::RHI::TextureFormat::R16_FLOAT, 2, "R16_FLOAT"},
    {Daedalus::RHI::TextureFormat::R32G32B32A32_FLOAT, 16, "R32G32B32A32_FLOAT"},
};
}  // namespace

namespace Daedalus::Render
{
int RunFormatProbe(Daedalus::RHI::BackendApi api)
{
    using namespace Daedalus::RHI;

    std::fprintf(stderr, "\n=== texture format byte-size probe ===\n");

    DeviceDesc desc;
    desc.api = api;
    desc.enable_validation = (std::getenv("Daedalus_NO_VALIDATION") == nullptr);
    desc.frames_in_flight = 2;
    desc.debug_name = "DaedalusFormatProbe";

    Device* device = Device::Create(desc);
    if (device == nullptr)
    {
        std::fprintf(stderr, "[format-probe] FAILED: could not create device\n");
        return 1;
    }

    auto window = std::make_unique<Daedalus::GlfwWindow>();
    Daedalus::WindowCreateInfo window_info;
    window_info.width = 64;
    window_info.height = 64;
    window_info.title = "Daedalus format probe";
    window_info.is_visible = (std::getenv("Daedalus_VISIBLE") != nullptr);
    window->Initialize(window_info);

    SwapChainDesc swap_desc;
    swap_desc.native_window = window->GetNativeWindowHandle();
    swap_desc.width = 64;
    swap_desc.height = 64;
    swap_desc.vsync = false;

    const SwapChainHandle swap_chain = device->CreateSwapChain(swap_desc);
    if (!Step(swap_chain.IsValid(), "CreateSwapChain"))
    {
        Device::Destroy(device);
        window->ShutdownSystem();
        return 1;
    }

    // 【与 render_pass_probe 同一个契约】BeginFrame 取到的那张后备缓冲
    // 在 EndFrame 时会被呈现，所以每一帧都必须让它回到 Present。
    // 本探针只碰离屏纹理，但这条契约对**每一帧**都成立。
    const auto end_frame_cleanly = [&](CommandList* cmd)
    {
        const TextureHandle bb = device->GetCurrentBackBuffer(swap_chain);
        if (cmd != nullptr && bb.IsValid())
        {
            cmd->Transition(bb, ResourceState::Present, ResourceState::RenderTarget);
            cmd->Transition(bb, ResourceState::RenderTarget, ResourceState::Present);
        }
        if (cmd != nullptr)
        {
            cmd->End();
        }
        device->EndFrame();
    };

    bool ok = true;
    int cases_run = 0;
    int cases_passed = 0;

    for (const FormatCase& c : kCases)
    {
        // ── ① 共用的那张表必须同意写在表里的字面值 ────────────────
        const uint32_t table_size = GetFormatByteSize(c.format);
        ok &= Step(table_size == c.expected_bytes_per_pixel, c.name != nullptr ? c.name : "?");

        const uint32_t bpp = c.expected_bytes_per_pixel;

        // ── ② 造一段已知数据 ─────────────────────────────────────
        // 【为什么每行用不同的字节】如果行距算错，行与行之间就会互相
        // 错位；而"每行内容不同"才让这种错位变成可观测的字节差异。
        // 全填同一个值的话，错位之后看起来可能仍然一样。
        const uint32_t tight_pitch = kWidth * bpp;
        std::vector<uint8_t> source(static_cast<size_t>(tight_pitch) * kHeight);
        for (uint32_t y = 0; y < kHeight; ++y)
        {
            for (uint32_t x = 0; x < tight_pitch; ++x)
            {
                source[static_cast<size_t>(y) * tight_pitch + x] =
                    static_cast<uint8_t>((y * 37u + x * 11u + 3u) & 0xFFu);
            }
        }

        // ── ③ 建纹理，带初始数据 ─────────────────────────────────
        TextureDesc tex_desc;
        tex_desc.width = kWidth;
        tex_desc.height = kHeight;
        tex_desc.depth = 1;
        tex_desc.mip_levels = 1;
        tex_desc.array_size = 1;
        tex_desc.format = c.format;
        tex_desc.is_render_target = false;
        // 直接建成 CopySrc：本探针只回读，不画。
        tex_desc.initial_state = ResourceState::CopySrc;
        tex_desc.initial_data = source.data();
        tex_desc.debug_name = c.name;

        const TextureHandle texture = device->CreateTexture(tex_desc);
        if (!Step(texture.IsValid(), "CreateTexture with initial_data"))
        {
            continue;
        }

        // ── ④ 问后端要回读要求，并按它建缓冲 ─────────────────────
        TextureCopy region;
        region.texture = texture;
        region.mip_level = 0;
        region.array_slice = 0;
        region.x = 0;
        region.y = 0;
        region.z = 0;
        region.width = kWidth;
        region.height = kHeight;
        region.depth = 1;
        region.dst_offset = 0;

        const TextureCopyRequirements req = device->QueryTextureCopyRequirements(region);
        if (!Step(req.row_pitch > 0 && req.total_bytes > 0,
                  "QueryTextureCopyRequirements returned a usable layout"))
        {
            device->Destroy(texture);
            continue;
        }

        // 【这里能直接看出行距对不对，而且界限必须卡紧】
        //
        // 下界：紧凑行距是 width * bpp，后端只可能往上对齐，不会更小。
        // 上界：后端**最多**向上对齐到 256（D3D12 的
        //       D3D12_TEXTURE_DATA_PITCH_ALIGNMENT），所以
        //       row_pitch < tight_pitch + 256。
        //
        // 【为什么上界这一条不能省】第一版只写了 `>= tight_pitch`，
        // 而宽度取 32 时它抓不到任何东西：R16_FLOAT 正确值 64 与
        // 错误值 128 **都会对齐到 256**，两个方向都满足 `>= 64`。
        // 加上上界、并把宽度提到 128，错的才会掉到区间外面。
        //
        // 也就是说：这一条断言只有在"输入选得够狠"时才成立。
        // 判据本身写对了还不够，**喂给它的数据也得有鉴别力。**
        ok &= Step(req.row_pitch >= tight_pitch && req.row_pitch < tight_pitch + 256u,
                   "row_pitch is width*bpp rounded up to alignment, not a guess");

        // ── 【P1c-1 / R-06：dst_offset 对齐必须由后端回报】────────────
        //
        // 【为什么这条必须在两后端上分别校验】
        // 同一个 dst_offset 在 D3D12 上要求 512 的倍数、在 Vulkan 上只要 4
        // —— 差 128 倍。公共层若没有这个字段，上层只能"在某个后端上被拒绝"
        // 才发现；而 D3D12 侧那条拒绝在 release 下可能根本不存在。
        //
        // 【判据不是"非零"】非零只证明填了数字；这里要求它**正好等于**
        // 该 API 的硬约束：这是"后端如实报告"而不是"看起来有个值"。
        const uint32_t expected_alignment =
            (api == Daedalus::RHI::BackendApi::D3D12) ? 512u : 4u;
        std::fprintf(stderr,
                     "[format-probe] dst_offset_alignment=%u (expected %u for %s)\n",
                     req.dst_offset_alignment,
                     expected_alignment,
                     (api == Daedalus::RHI::BackendApi::D3D12) ? "D3D12" : "Vulkan");
        ok &= Step(req.dst_offset_alignment == expected_alignment,
                   "dst_offset_alignment reported by the backend (D3D12 512 / Vulkan 4)");

        BufferDesc rb_desc;
        rb_desc.usage = BufferUsage::CpuWritable | BufferUsage::CopyDst;
        rb_desc.size = req.total_bytes;
        rb_desc.debug_name = "FormatProbeReadback";
        const BufferHandle readback = device->CreateBuffer(rb_desc);
        if (!Step(readback.IsValid(), "CreateBuffer(readback)"))
        {
            device->Destroy(texture);
            continue;
        }
        region.dst_buffer = readback;

        // ── ⑤ 录一次拷贝 ─────────────────────────────────────────
        {
            device->BeginFrame();
            CommandList* cmd = device->GetCommandList();
            cmd->Begin();
            cmd->CopyTextureToBuffer(region);
            end_frame_cleanly(cmd);
        }

        device->WaitIdle();

        // ── ⑥ 逐行比对 ───────────────────────────────────────────
        ++cases_run;
        const Device::MappedBuffer mapped = device->MapBuffer(readback);
        if (!Step(mapped.is_valid && mapped.row_pitch > 0, "MapBuffer returned a valid pointer"))
        {
            device->Destroy(readback);
            device->Destroy(texture);
            continue;
        }

        const uint8_t* base = static_cast<const uint8_t*>(mapped.data);
        uint64_t mismatched = 0;
        uint64_t compared = 0;
        uint32_t first_bad_row = 0;
        uint32_t first_bad_byte = 0;
        bool have_bad = false;

        for (uint32_t y = 0; y < kHeight; ++y)
        {
            const uint8_t* got = base + static_cast<size_t>(y) * mapped.row_pitch;
            const uint8_t* want = source.data() + static_cast<size_t>(y) * tight_pitch;
            for (uint32_t x = 0; x < tight_pitch; ++x)
            {
                ++compared;
                if (got[x] != want[x])
                {
                    ++mismatched;
                    if (!have_bad)
                    {
                        have_bad = true;
                        first_bad_row = y;
                        first_bad_byte = x;
                    }
                }
            }
        }

        std::fprintf(stderr,
                     "[format-probe] %-18s bpp=%u tight_pitch=%u readback row_pitch=%u "
                     "compared=%llu mismatched=%llu\n",
                     c.name,
                     bpp,
                     tight_pitch,
                     mapped.row_pitch,
                     static_cast<unsigned long long>(compared),
                     static_cast<unsigned long long>(mismatched));

        if (have_bad)
        {
            std::fprintf(
                stderr,
                "[format-probe]   first mismatch at row %u byte %u: got %u want %u\n",
                first_bad_row,
                first_bad_byte,
                static_cast<unsigned>(
                    base[static_cast<size_t>(first_bad_row) * mapped.row_pitch + first_bad_byte]),
                static_cast<unsigned>(
                    source[static_cast<size_t>(first_bad_row) * tight_pitch + first_bad_byte]));
        }

        const bool this_case_ok = (mismatched == 0) && (compared > 0);
        ok &= Step(this_case_ok,
                   "upload + readback round-trips every byte (a wrong bytes-per-pixel "
                   "anywhere fails this)");
        if (this_case_ok)
        {
            ++cases_passed;
        }

        device->UnmapBuffer(readback);
        device->Destroy(readback);
        device->Destroy(texture);
    }

    // ── 子区域拷贝：全项目从来没有人用过非零的 x / y / 部分宽高 ──
    //
    // 【为什么这一条必须单独测】
    // 我 grep 过全部 `region.x/y/z =` 赋值：**只有 0**；
    // `region.width/height` 只有整张图的尺寸。也就是说"盒子的原点 +
    // 部分宽度"这条路径在整个项目里**一次都没被执行过**。
    //
    // 而两个 API 恰好在这一点上形状不同：
    //     D3D12   D3D12_BOX{left, top, front, right, bottom, back}
    //             —— 右/下/后是**开区间**
    //     Vulkan  VkBufferImageCopy{imageOffset, imageExtent}
    //             —— 偏移 + 尺寸
    // 一个 off-by-one，或者把行距按**整张图的宽度**算而不是按**拷贝区域的
    // 宽度**算，都会让数据整体错位 —— 而且不报错。
    //
    // 判据：只拷 x=16, y=3 处 32x4 的一块，逐字节比对它是否等于源数据的
    // **同一块**。行距若按 128（整张图）而不是 32（区域）算，
    // 从第二行起就全部对不上。
    {
        constexpr uint32_t sub_x = 16;
        constexpr uint32_t sub_y = 3;
        constexpr uint32_t sub_w = 32;
        constexpr uint32_t sub_h = 4;
        constexpr uint32_t sub_bpp = 1;  // R8_UNORM
        constexpr uint32_t full_pitch = kWidth * sub_bpp;

        std::vector<uint8_t> source(static_cast<size_t>(full_pitch) * kHeight);
        for (uint32_t y = 0; y < kHeight; ++y)
        {
            for (uint32_t x = 0; x < full_pitch; ++x)
            {
                source[static_cast<size_t>(y) * full_pitch + x] =
                    static_cast<uint8_t>((y * 37u + x * 11u + 3u) & 0xFFu);
            }
        }

        TextureDesc td;
        td.width = kWidth;
        td.height = kHeight;
        td.depth = 1;
        td.mip_levels = 1;
        td.array_size = 1;
        td.format = TextureFormat::R8_UNORM;
        td.is_render_target = false;
        td.initial_state = ResourceState::CopySrc;
        td.initial_data = source.data();
        td.debug_name = "FormatProbeSubRegion";

        const TextureHandle sub_tex = device->CreateTexture(td);
        if (Step(sub_tex.IsValid(), "CreateTexture for the sub-region copy"))
        {
            TextureCopy sub;
            sub.texture = sub_tex;
            sub.mip_level = 0;
            sub.array_slice = 0;
            sub.x = sub_x;
            sub.y = sub_y;
            sub.z = 0;
            sub.width = sub_w;
            sub.height = sub_h;
            sub.depth = 1;
            sub.dst_offset = 0;

            const TextureCopyRequirements sub_req = device->QueryTextureCopyRequirements(sub);
            // 【行距必须以区域宽度为下界，而不是整张图的宽度】
            // 这一句本身就能抓住"按整张图算行距"的写法。
            ok &= Step(sub_req.row_pitch >= sub_w * sub_bpp &&
                           sub_req.row_pitch < sub_w * sub_bpp + 256u,
                       "sub-region row_pitch comes from the REGION width, not the texture width");

            BufferDesc sub_rb;
            sub_rb.usage = BufferUsage::CpuWritable | BufferUsage::CopyDst;
            // 【多给 512 字节，是给下面的"未对齐"用例留的余地】
            // 不留余地的话，dst_offset=2 会先被**缓冲太小**那条检查拦下 ——
            // 于是对齐检查永远走不到，而日志里确实有一条拒绝，
            // 看起来像"对齐检查生效了"。**两条检查的先后顺序会
            // 让前一条掩盖后一条**，这一点实测踩到过。
            sub_rb.size = sub_req.total_bytes + 512;
            sub_rb.debug_name = "FormatProbeSubRegionReadback";
            const BufferHandle sub_buf = device->CreateBuffer(sub_rb);

            if (sub_buf.IsValid())
            {
                sub.dst_buffer = sub_buf;
                {
                    device->BeginFrame();
                    CommandList* cmd = device->GetCommandList();
                    cmd->Begin();
                    cmd->CopyTextureToBuffer(sub);
                    end_frame_cleanly(cmd);
                }
                device->WaitIdle();

                const Device::MappedBuffer m = device->MapBuffer(sub_buf);
                if (Step(m.is_valid && m.row_pitch > 0, "MapBuffer(sub-region readback)"))
                {
                    const uint8_t* base = static_cast<const uint8_t*>(m.data);
                    uint64_t bad = 0;
                    uint64_t compared = 0;
                    uint32_t first_bad_row = 0;
                    uint32_t first_bad_byte = 0;
                    bool have_bad = false;
                    for (uint32_t j = 0; j < sub_h; ++j)
                    {
                        const uint8_t* got = base + static_cast<size_t>(j) * m.row_pitch;
                        const uint8_t* want = source.data() +
                                              static_cast<size_t>(sub_y + j) * full_pitch +
                                              sub_x * sub_bpp;
                        for (uint32_t i = 0; i < sub_w * sub_bpp; ++i)
                        {
                            ++compared;
                            if (got[i] != want[i])
                            {
                                ++bad;
                                if (!have_bad)
                                {
                                    have_bad = true;
                                    first_bad_row = j;
                                    first_bad_byte = i;
                                }
                            }
                        }
                    }
                    std::fprintf(stderr,
                                 "[format-probe] sub-region x=%u y=%u %ux%u: row_pitch=%u "
                                 "compared=%llu mismatched=%llu\n",
                                 sub_x,
                                 sub_y,
                                 sub_w,
                                 sub_h,
                                 m.row_pitch,
                                 static_cast<unsigned long long>(compared),
                                 static_cast<unsigned long long>(bad));
                    if (have_bad)
                    {
                        std::fprintf(stderr,
                                     "[format-probe]   first mismatch at sub-row %u byte %u\n",
                                     first_bad_row,
                                     first_bad_byte);
                    }
                    ok &= Step(bad == 0 && compared > 0,
                               "a SUB-REGION copy reads back exactly that sub-region");
                    device->UnmapBuffer(sub_buf);
                }

                // ── 未对齐的 dst_offset 必须被拒绝 ───────────────────
                //
                // 【为什么在这里主动打一次】
                // 本轮给两个后端各加了一条 dst_offset 对齐检查，而**没有任何
                // 调用方会传未对齐的值** —— 也就是说那两条检查如果写错了
                // （比如写成 `% 4` 而漏掉 D3D12 的 512），不会有任何东西发现。
                //
                // 这与项目里那条"零调用点的函数等于没实现"是同一条：
                // **一条永远不会被走到的检查，和一条不存在的检查一样。**
                //
                // 判据在验收脚本里：日志必须出现这条拒绝。
                // 2 对两个后端都未对齐（D3D12 要 512，Vulkan 要 4），
                // 所以这里断言的是**两个后端一致的**那部分。
                //
                // 【缓冲必须留有余地】见上面 sub_rb.size 那一段：
                // 缓冲正好等于 total_bytes 时，dst_offset=2 会先被
                // "缓冲太小"拦下，对齐检查根本走不到 —— 而日志里照样有
                // 一条拒绝，看起来像是它生效了。
                {
                    std::fprintf(stderr,
                                 "[format-probe] the next backend message MUST be a refusal "
                                 "(expected, NOT a failure): dst_offset=2 is misaligned\n");
                    TextureCopy bad = sub;
                    bad.dst_offset = 2;
                    device->BeginFrame();
                    CommandList* cmd = device->GetCommandList();
                    cmd->Begin();
                    cmd->CopyTextureToBuffer(bad);
                    end_frame_cleanly(cmd);
                }

                device->Destroy(sub_buf);
            }
            device->Destroy(sub_tex);
        }
    }

    // ── 悬垂句柄：销毁、复用槽位、再拿旧句柄销毁一次 ──────────────
    //
    // 【为什么要主动打这一次】
    // 本轮把 Vulkan 的 `Destroy(texture)` 改成与另外十五个重载一致：
    // 重复销毁**静默**，悬垂句柄**报出来**（带 idx/gen）。
    // 而**没有任何调用方会拿悬垂句柄去销毁** —— 不主动触发的话，
    // 那条新分支就是零调用点。
    //
    // 它守的失效模式是真实的：用悬垂句柄调 Destroy，释放的是
    // **此刻住在那个槽位里的另一个资源**。画面上的表现是
    // 一张还在用的纹理被悄悄销毁。
    {
        TextureDesc stale_desc;
        stale_desc.width = 8;
        stale_desc.height = 8;
        stale_desc.depth = 1;
        stale_desc.mip_levels = 1;
        stale_desc.array_size = 1;
        stale_desc.format = TextureFormat::R8_UNORM;
        stale_desc.is_render_target = false;
        stale_desc.initial_state = ResourceState::CopySrc;
        stale_desc.debug_name = "FormatProbeStale";

        const TextureHandle first = device->CreateTexture(stale_desc);
        device->Destroy(first);

        // 再建一张：池会复用刚才那个槽位，并把世代 +1
        const TextureHandle second = device->CreateTexture(stale_desc);

        if (first.IsValid() && second.IsValid())
        {
            ok &= Step(first != second,
                       "recreating after a destroy yields a DIFFERENT handle (generation bumped)");

            std::fprintf(stderr,
                         "[format-probe] the next backend message MUST be a stale-handle report "
                         "(expected, NOT a failure): destroying with a dangling handle\n");
            device->Destroy(first);  // first 已经悬垂
        }
        device->Destroy(second);
    }

    // 【这一条断言的是"探针真的跑了"】
    // 三个格式一个都没跑成的话，上面的循环会一条断言都不发 ——
    // 而"没有失败"与"没有运行"在输出里长得一模一样。
    ok &= Step(cases_run == 3 && cases_passed == 3,
               "all three non-4-byte formats round-tripped end to end");

    std::fprintf(stderr,
                 "[format-probe] summary: %d/%d format(s) round-tripped, %d step failure(s)\n",
                 cases_passed,
                 cases_run,
                 g_step_failures);

    device->DestroySwapChain(swap_chain);
    device->WaitIdle();
    Device::Destroy(device);
    window->ShutdownSystem();

    const bool all_passed = ok && g_step_failures == 0;
    std::fprintf(stderr,
                 all_passed ? "[format-probe] ALL PASSED\n" : "[format-probe] FAILURES PRESENT\n");
    return all_passed ? 0 : 1;
}
}  // namespace Daedalus::Render
