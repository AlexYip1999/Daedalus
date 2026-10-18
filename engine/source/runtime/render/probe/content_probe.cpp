//
// probe/content_probe.cpp —— glTF 最小子集的 headless 探针（P4 / D19）
//
// 【为什么它不需要 GPU】加载器是纯 CPU 的（`resource/gltf_loader.*`）。
// 这个探针的价值就在于：**内容管线的第一段（解析）可以在没有设备、
// 没有交换链、没有窗口的情况下被断言**。它把"读模型"从"画模型"里
// 拆了出来 —— 后者要 GPU，前者不该要。
//
// 【判据分两层】
//   ① 正向：合法的 `minimal.gltf` 被正确解析（数量、坐标、TRS、索引）；
//   ② 反向：坏 JSON / 不存在的文件**必须被拒绝且给出非空错误**。
// 只有 ① 的检查在"加载器永远返回空资产"时也能通过一半 ——
// ② 才是"错误路径可达"的证明。
//
// 【与其它探针同一纪律】每条判据都打印 ok/FAILED，最终结果行是
// `DAEDALUS_RESULT check=content`，退出码参与 `--test-all`。

#include "runtime/render/resource/gltf_loader.hpp"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>

namespace Daedalus::Render
{
namespace
{
int g_failures = 0;

bool Step(bool ok, const char* what)
{
    if (!ok)
    {
        ++g_failures;
    }
    std::fprintf(stderr, "[content-probe] %-56s %s\n", what, ok ? "ok" : "FAILED");
    return ok;
}

bool Near(float a, float b)
{
    return std::fabs(a - b) < 0.0001f;
}
}  // namespace

int RunContentProbe(const char* asset_dir)
{
    g_failures = 0;
    std::fprintf(stderr, "\n=== content probe (P4 / D19) -- glTF minimal subset ===\n");

    const std::string dir = asset_dir != nullptr ? asset_dir : "";
    const std::string gltf_path = dir + "/minimal.gltf";
    const std::string malformed_path = dir + "/malformed.gltf";
    const std::string missing_path = dir + "/does_not_exist.gltf";

    char error[256] = {};

    // ── ① 正向解析 ──────────────────────────────────────────────
    Daedalus::Resource::GltfAsset asset;
    const bool loaded =
        Daedalus::Resource::LoadGltfFile(gltf_path.c_str(), asset, error, sizeof(error));
    Step(loaded, "a valid .gltf loads without error");
    if (!loaded)
    {
        std::fprintf(stderr, "[content-probe] loader error: %s\n", error);
        std::fprintf(stderr, "DAEDALUS_RESULT schema=1 check=content ok=0 reason=load_failed\n");
        return 1;
    }

    Step(asset.meshes.size() == 1, "mesh count is 1");
    Step(asset.primitives.size() == 1, "primitive count is 1");
    Step(asset.nodes.size() == 2, "node count is 2");
    Step(asset.roots.size() == 2, "both nodes are scene roots");

    if (!asset.primitives.empty())
    {
        const Daedalus::Resource::GltfPrimitive& primitive = asset.primitives[0];
        Step(primitive.vertex_count == 4, "quad primitive has 4 vertices");
        Step(primitive.positions.size() == 12, "POSITION has 4 x vec3 floats");
        Step(primitive.normals.size() == 12, "NORMAL has 4 x vec3 floats");
        Step(primitive.colors.size() == 16, "COLOR_0 has 4 x vec4 floats (normalized to 1.0 alpha)");
        Step(primitive.indices.size() == 6, "indices have 6 entries (u16 -> u32)");

        if (primitive.positions.size() >= 3)
        {
            const bool corner_ok = Near(primitive.positions[0], -0.5f) &&
                                   Near(primitive.positions[1], -0.5f) &&
                                   Near(primitive.positions[2], 0.0f);
            Step(corner_ok, "first POSITION matches the fixture (-0.5, -0.5, 0)");
        }
        if (primitive.normals.size() >= 3)
        {
            const bool normal_ok = Near(primitive.normals[0], 0.0f) &&
                                   Near(primitive.normals[1], 0.0f) &&
                                   Near(primitive.normals[2], 1.0f);
            Step(normal_ok, "first NORMAL is +Z");
        }
        if (primitive.indices.size() == 6)
        {
            // 夹具的索引是 (0,1,2) / (0,2,3)：从位于 z=-2.6 的相机看是
            // 逆时针正面，因此 `--scene-asset-probe` 能真的把它画出来
            // （背面剔除不会把它剔掉；翻转绕序后会变成全清屏色）。
            const bool indices_ok = primitive.indices[0] == 0 && primitive.indices[1] == 1 &&
                                    primitive.indices[2] == 2 && primitive.indices[5] == 3;
            Step(indices_ok, "index order matches the fixture (front face towards the camera)");
        }
    }

    if (asset.nodes.size() == 2)
    {
        Step(asset.nodes[1].translation[0] == 1.0f && asset.nodes[1].translation[1] == 0.0f,
             "node 1 carries the fixture TRS translation (1, 0, 0)");
        Step(asset.nodes[0].rotation[3] == 1.0f && asset.nodes[0].scale[0] == 1.0f,
             "identity rotation/scale are filled from defaults");
    }

    // ── ② 反向：错误必须被拒绝，且理由非空 ───────────────────────
    {
        Daedalus::Resource::GltfAsset broken;
        char broken_error[256] = {};
        const bool rejected = !Daedalus::Resource::LoadGltfFile(
            malformed_path.c_str(), broken, broken_error, sizeof(broken_error));
        Step(rejected && broken_error[0] != '\0',
             "malformed JSON is rejected with a non-empty error");
        Step(broken.primitives.empty(), "a failed load leaves no partial primitives behind");
    }
    {
        Daedalus::Resource::GltfAsset missing;
        char missing_error[256] = {};
        const bool rejected = !Daedalus::Resource::LoadGltfFile(
            missing_path.c_str(), missing, missing_error, sizeof(missing_error));
        Step(rejected && missing_error[0] != '\0',
             "a missing file is rejected with a non-empty error");
    }

    // ── ③ 可复现：同一文件加载两次结果一致 ───────────────────────
    {
        Daedalus::Resource::GltfAsset second;
        char second_error[256] = {};
        const bool loaded_again =
            Daedalus::Resource::LoadGltfFile(gltf_path.c_str(), second, second_error, sizeof(second_error));
        const bool same = loaded_again && second.primitives.size() == asset.primitives.size() &&
                          second.nodes.size() == asset.nodes.size() &&
                          (asset.primitives.empty() || second.primitives[0].indices.size() ==
                                                           asset.primitives[0].indices.size());
        Step(same, "loading the same file twice produces the same asset shape");
    }

    const bool ok = g_failures == 0;
    std::fprintf(stderr, "DAEDALUS_RESULT schema=1 check=content ok=%d primitives=%zu "
                         "vertices=%u indices=%zu nodes=%zu failures=%d\n",
                 ok ? 1 : 0,
                 asset.primitives.size(),
                 asset.primitives.empty() ? 0u : asset.primitives[0].vertex_count,
                 asset.primitives.empty() ? 0u : asset.primitives[0].indices.size(),
                 asset.nodes.size(),
                 g_failures);
    return ok ? 0 : 1;
}

}  // namespace Daedalus::Render
