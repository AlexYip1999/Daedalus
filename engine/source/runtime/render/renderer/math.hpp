#pragma once
//
// renderer/math.hpp —— 渲染需要的**唯一一份**矩阵数学
//
// ─────────────────────────────────────────────────────────────────────
// 【这个文件是合并出来的，而合并的依据是"逐字符相同"】
//
// 在此之前，同一套数学在仓库里有**三份**：
//
//   renderer/scene_frame.hpp     规范的那份（场景 + 相机在用）
//   probe/probe_common.hpp       一份完整副本 —— **实测零调用点**
//   probe/cube_probe.cpp         自己的第三份（正在用）
//
// 三份都在注释里写着"以后接 GeoMath"，而 `core/math/GeoMath.hpp`
// （931 行、带 SSE 特化）**自己一行都没被调用过**。那一整套已于
// 2026-09 连同同样零调用点的 `core/memory/` 一起删除。
//
// 【为什么敢合并】不是"看起来一样"，是**逐字符比对过**：
// cube_probe 的 `Mat4` / `Identity` / `Multiply` / `MakePerspective`
// 与这里**一字不差**；它的 `MakeWorld` / `MakeTilt` 就是这里的
// `MakeRotationY` / `MakeRotationX`，也只是名字不同。
// 唯一真实的差异是它的 `FrameConstants` 多了一个 `float padding[3]` ——
// 而那个填充本来就是这个文件的历史注释里判过死刑的东西。
//
// **等价性由文本同一保证，不由论证保证。** 这是本文件能放心合并的全部理由。
// ─────────────────────────────────────────────────────────────────────
//
// 【约定：行主序、行向量、左手系、z 落在 [0,1]】
//
// 必须与 HLSL 对齐：那边是 `mul(float4(pos,1), matrix)`，也就是
// "行向量右乘矩阵"。所以这里是行主序，平移在**第 4 行**。
// 写反了的表现是整个场景被转置 —— 相机位置、旋转全部错乱，而且不报任何错。
//
// 深度落在 [0,1]（D3D 约定）而不是 [-1,1]（OpenGL 约定）——
// `MakePerspective` 的 `m[2][3] = 1` 与 `m[2][2] = far/(far-near)` 就是这个意思。
// **这一条是从代码反推出来的**，完整的推导在 `camera.hpp` 的文件头。
//
// 【为什么"浮点逐位相同"在这里是硬要求】
// 几个渲染探针的验收判据是一串**确定的像素计数**
// （`--scene` 的 `43699/877901/0/7`、`--cube-probe` 的 `173756/56644`）。
// 矩阵运算只要乘法次序或表达式形式有一点不同，结果就可能差一个最低位，
// 进而让插值出的颜色差一个字节 —— 那时计数就会变，而**那种差异指向的是
// 数学实现的细节，不是你要验证的东西**。
//
// 所以本文件的任何改动都必须先证明"逐位不变"，而不是"看起来一样"。
// ─────────────────────────────────────────────────────────────────────
//
#include <cmath>

namespace Daedalus::Renderer
{

// 4x4 矩阵（行主序）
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

// 行主序 + 行向量约定下的 TRS（P4b / D19）：
//   v' = v * S * R * T
// 旋转用 glTF 的四元数（xyzw，与 `GltfNode::rotation` 的存储顺序一致）。
//
// 【为什么单独一个函数，而不是三个矩阵乘出来】行向量约定下"先缩放再旋转
// 再平移"的乘法次序很容易写反，而写反的症状是模型位置对、姿态错；
// 一次写完并在这里注释死次序，比三处 Multiply 更可靠。
// 【不改变任何既有路径】旧场景仍走 `MakeRotationY/MakeRotationX/MakeTranslation`
// 的组合，本函数只被 glTF 实例使用 —— 四组合签名因此逐位不变。
inline Mat4 MakeTRS(const float translation[3], const float rotation[4], const float scale[3])
{
    const float x = rotation[0];
    const float y = rotation[1];
    const float z = rotation[2];
    const float w = rotation[3];
    const float xx = x * x;
    const float yy = y * y;
    const float zz = z * z;
    const float xy = x * y;
    const float xz = x * z;
    const float yz = y * z;
    const float wx = w * x;
    const float wy = w * y;
    const float wz = w * z;

    // 四元数 -> 旋转矩阵（行主序）。
    const float r00 = 1.0f - 2.0f * (yy + zz);
    const float r01 = 2.0f * (xy + wz);
    const float r02 = 2.0f * (xz - wy);
    const float r10 = 2.0f * (xy - wz);
    const float r11 = 1.0f - 2.0f * (xx + zz);
    const float r12 = 2.0f * (yz + wx);
    const float r20 = 2.0f * (xz + wy);
    const float r21 = 2.0f * (yz - wx);
    const float r22 = 1.0f - 2.0f * (xx + yy);

    Mat4 result = Identity();
    result.m[0][0] = r00 * scale[0];
    result.m[0][1] = r01 * scale[0];
    result.m[0][2] = r02 * scale[0];
    result.m[1][0] = r10 * scale[1];
    result.m[1][1] = r11 * scale[1];
    result.m[1][2] = r12 * scale[1];
    result.m[2][0] = r20 * scale[2];
    result.m[2][1] = r21 * scale[2];
    result.m[2][2] = r22 * scale[2];
    result.m[3][0] = translation[0];
    result.m[3][1] = translation[1];
    result.m[3][2] = translation[2];
    return result;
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

// ─────────────────────────────────────────────────────────────────────
// 【原来的 `MakeViewFromZ` 已被删除，这是它的墓志铭】
//
// 它曾经是这里唯一的"视图矩阵"：
//
//     inline Mat4 MakeViewFromZ(float z_distance)
//     {
//         return MakeTranslation(0.0f, 0.0f, z_distance);
//     }
//
// 那是**没有相机时的权宜之计** —— 它只能表达"沿 Z 轴平移"，
// 而这恰好是当时所有场景唯一需要的机位。
//
// `Camera`（2026-09）出现之后它一个调用者都没有了：相机自己算 view，
// 而且能表达任意机位。留着一个"只会平移的视图矩阵"是有害的 ——
// 下一个人会以为那就是视图矩阵的构造方式。
//
// 删它不改变任何浮点结果：它从来只是 `MakeTranslation` 的别名，
// 而 `MakeTranslation` 留在上面。
// ─────────────────────────────────────────────────────────────────────

}  // namespace Daedalus::Renderer
