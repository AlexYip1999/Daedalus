#pragma once
//
// resource/gltf_loader.hpp —— glTF 2.0 的**最小子集**加载器（P4 / D19）
//
// 【它是什么】
// 把 `.gltf`（JSON + buffer）解析成**中性的 CPU 数据**：顶点位置/法线/颜色
// 与索引、节点 TRS。它不创建 GPU 资源、不认识 `StandardVertex`、也不碰
// 设备 —— 所以它是纯 CPU 的、可以在 headless 探针里被断言（`--content-probe`）。
//
// 【明确支持的子集】（蓝图 D19："glTF 实例列表（不自造 JSON）"）
//   * asset.version 2.x
//   * buffers：`data:...;base64,` 内嵌 URI 或相对路径外部文件
//   * bufferViews / accessors：POSITION/NORMAL（float32 VEC3）、
//     COLOR_0（float32 VEC4 或 unsigned byte normalized）、索引 u16/u32
//   * meshes/primitives：mode = TRIANGLES(4)
//   * nodes：mesh + translation/rotation/scale（TRS）；scenes 的根节点列表
//
// 【明确不支持，遇到即报错，不静默丢弃】
//   * 节点层级（children）/ matrix / skins / morph targets / animations
//   * 材质、纹理、采样器（材质由场景代码决定，不读 glTF 材质图）
//   * 稀疏 accessor、交错外的异常 stride 组合、多 scene 的选择
//
// 【为什么遇到不支持就报错而不是忽略】静默忽略一层节点会让"模型少了一半"
// 看起来像渲染 bug；一条带 token 的错误指回加载器。这是"失败显式传播"
// （B5）在内容层的同一条纪律。
//
// 【所有权/生命周期】返回的是 `std::vector`，调用方拥有；没有全局状态。
// 同一文件可以被重复加载（探针会加载两次做稳定性判据）。
// ─────────────────────────────────────────────────────────────────────

#include <cstdint>
#include <vector>

namespace Daedalus::Resource
{

struct GltfPrimitive
{
    // 每顶点 3 个 float；size = vertex_count * 3。
    std::vector<float> positions;
    // 可为空（glTF 里 NORMAL 是可选的）。非空时 size == positions.size()。
    std::vector<float> normals;
    // 可为空。非空时 size = vertex_count * 4，已归一化到 [0,1]。
    std::vector<float> colors;
    // 可为空 → 调用方按 0..N-1 顺序索引。
    std::vector<uint32_t> indices;
    uint32_t vertex_count{0};
};

struct GltfMesh
{
    uint32_t first_primitive{0};
    uint32_t primitive_count{0};
};

struct GltfNode
{
    static constexpr uint32_t kNoMesh = 0xFFFFFFFFu;
    uint32_t mesh{kNoMesh};
    float translation[3]{0.0f, 0.0f, 0.0f};
    // 四元数 xyzw（glTF 的存储顺序就是 xyzw）。
    float rotation[4]{0.0f, 0.0f, 0.0f, 1.0f};
    float scale[3]{1.0f, 1.0f, 1.0f};
};

struct GltfAsset
{
    std::vector<GltfPrimitive> primitives;
    std::vector<GltfMesh> meshes;
    std::vector<GltfNode> nodes;
    // 第一个 scene 的根节点（最小子集只支持单 scene）。
    std::vector<uint32_t> roots;
};

// 从文件加载。失败返回 false 并把原因写进 `error`（始终以 '\0' 结尾）。
// 【错误信息是判据的一部分】`--content-probe` 会断言"坏文件被拒绝且错误非空"。
bool LoadGltfFile(const char* path, GltfAsset& out, char* error, size_t error_size);

}  // namespace Daedalus::Resource
