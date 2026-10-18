//
// 探针共用工具（数学 + 步骤报告）
//
// 【为什么放在 probe/ 而不是公共层】
// 这里的数学是"够用就好"的临时实现 —— 引擎里已经有 GeoMath.hpp，
// 但它没有矩阵求逆之外的相机构造，而且探针刻意只用最小依赖，
// 把可能的变量降到最少。所以它属于探针层，不是引擎的一部分。
//
// 【为什么当初没提取、现在提取】
// cube_probe 与 scene 程序都要用同一套矩阵约定（行主序、
// mul(vector, matrix)）。**两份会分叉的矩阵代码会产生"同一个场景
// 在两个程序里看起来不一样"这种最难查的不一致** —— 与着色器
// 字节码格式判断分叉是同一类问题。
//
#pragma once

#include <cmath>
#include <cstdio>

namespace Daedalus::Probe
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
// 我第一版在末尾加了一个 `float padding[3]`"为了对齐" —— 那是错的。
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
