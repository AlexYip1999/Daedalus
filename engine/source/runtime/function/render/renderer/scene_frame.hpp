#pragma once
//
// renderer/scene_frame.hpp —— 场景渲染需要的最小数学与常量布局
//
// 【它为什么存在，而不是留在 probe/probe_common.hpp 里】
//
// 这两样东西原来都住在探针层，但**它们从来不是探针专属的**：
//
//   * `Mat4` 与那几个 Make* 函数：场景渲染需要的矩阵构造
//   * `FrameConstants`：C++ 与 HLSL 之间的**结构体契约**，
//     由 `common.hlsli` 那边的布局决定 —— 与"这是个探针"毫无关系
//
// 真实场景（`scene/scene_context.cpp`）需要同一套东西。让引擎层的代码
// 去 include 探针层的头文件是依赖方向反了：**探针是引擎的使用者，不是它的依赖。**
//
// 【为什么是逐字保留，而不是改成用 core/math/GeoMath.hpp】
//
// 因为 `--scene` 的验收标准是"像素与改动前完全一致"，而浮点矩阵运算
// 只要乘法次序或表达式形式有一点不同，结果就可能差一个最低位，
// 进而让插值出的颜色差一个字节 —— 那时 geometry/clear 计数就会变，
// 而**这种差异指向的是数学实现的细节，不是我要验证的搬迁**。
//
// 所以这里保留原样，把"数学习惯"的收敛留给单独的一次改动去做。
// 那一天到来时，GeoMath 与这份实现必须**先被证明逐位等价**再合并 ——
// 而不是"看起来一样"就换掉。
//
#include <cmath>
#include <cstdint>

namespace Daedalus::Renderer
{

// ─────────────────────────────────────────────────────────────────────
// 4x4 矩阵（行主序）
//
// 【约定必须与 HLSL 对齐】HLSL 里用 `mul(float4(pos,1), matrix)`，
// 也就是"行向量右乘矩阵"。所以这里是行主序，平移在**第 4 行**。
// 写反了的表现是整个场景被转置 —— 相机位置、旋转全部错乱，
// 而且不会报任何错。
// ─────────────────────────────────────────────────────────────────────
struct Mat4
{
    float m[4][4];
};

inline Mat4 Identity()
{
    Mat4 r{};
    r.m[0][0] = r.m[1][1] = r.m[2][2] = r.m[3][3] = 1.0f;
    return r;
}

inline Mat4 Multiply(const Mat4& a, const Mat4& b)
{
    Mat4 r{};
    for (int i = 0; i < 4; ++i)
    {
        for (int j = 0; j < 4; ++j)
        {
            float sum = 0.0f;
            for (int k = 0; k < 4; ++k)
            {
                sum += a.m[i][k] * b.m[k][j];
            }
            r.m[i][j] = sum;
        }
    }
    return r;
}

// 绕 Y 轴旋转 + 均匀缩放
inline Mat4 MakeRotationY(float angle_radians, float scale)
{
    const float c = std::cos(angle_radians) * scale;
    const float s = std::sin(angle_radians) * scale;
    Mat4 r{};
    r.m[0][0] = c;
    r.m[0][2] = -s;
    r.m[1][1] = scale;
    r.m[2][0] = s;
    r.m[2][2] = c;
    r.m[3][3] = 1.0f;
    return r;
}

// 绕 X 轴旋转
inline Mat4 MakeRotationX(float angle_radians)
{
    const float c = std::cos(angle_radians);
    const float s = std::sin(angle_radians);
    Mat4 r = Identity();
    r.m[1][1] = c;
    r.m[1][2] = s;
    r.m[2][1] = -s;
    r.m[2][2] = c;
    return r;
}

inline Mat4 MakeTranslation(float x, float y, float z)
{
    Mat4 r = Identity();
    r.m[3][0] = x;
    r.m[3][1] = y;
    r.m[3][2] = z;
    return r;
}

// 透视投影，产出 D3D 约定的 NDC（z 落在 [0,1]）
inline Mat4 MakePerspective(float fov_y_radians, float aspect, float near_z, float far_z)
{
    const float h = 1.0f / std::tan(0.5f * fov_y_radians);
    const float w = h / aspect;
    Mat4 r{};
    r.m[0][0] = w;
    r.m[1][1] = h;
    r.m[2][2] = far_z / (far_z - near_z);
    r.m[2][3] = 1.0f;
    r.m[3][2] = -far_z * near_z / (far_z - near_z);
    return r;
}

// 相机放在 +Z 看向原点。z_distance 越大看得越远。
inline Mat4 MakeViewFromZ(float z_distance)
{
    return MakeTranslation(0.0f, 0.0f, z_distance);
}

// ─────────────────────────────────────────────────────────────────────
// 与 HLSL 的 FrameConstants 逐字段对应
//
// 【布局必须逐字节一致，而这一条最初写错了】
// 第一版在末尾加了一个 `float padding[3]`"为了对齐" —— 那是错的。
// HLSL 里 `float3 camera_position; float time_seconds;` 恰好占满
// 16 字节（float3 按 16 对齐，后 4 字节正好放 float），**不需要补充**。
// 多出来的 12 字节会让 time_seconds 的偏移错位，而 HLSL 侧读到的
// 就是垃圾 —— 症状是时间相关的东西不对，而矩阵（在它之前）是对的，
// 所以看起来"大部分正常"，最难查。
//
// 下面这个 static_assert 就是抓它的东西。这类跨语言布局问题
// 值得一律用静态断言钉住：**编译器能算的，不要靠人眼对。**
// ─────────────────────────────────────────────────────────────────────
struct FrameConstants
{
    Mat4 view;
    Mat4 proj;
    Mat4 view_proj;
    float camera_position[3];
    float time_seconds;
};

// 3 个矩阵 192 字节 + 一个 float4（camera_position 的 12 字节与
// time_seconds 共用 16 字节槽位）= 208
static_assert(sizeof(FrameConstants) == 208,
              "FrameConstants 的布局必须与 HLSL 侧一致（3x64 + 16）");

}  // namespace Daedalus::Renderer
