#pragma once
//
// renderer/camera.hpp —— 一台透视相机
//
// 【它只做一件事】把"相机在哪、看什么、多广"变成三个矩阵。
// 它不认识场景、不认识设备、不认识帧 —— 那些都在它上面。
//
// 【为什么现在做】见 docs/renderer-layer-proposal.md §5 的"计划中的部分"：
//
//   * **视锥剔除**："需要相机，相机的形状还没定" —— 那句话现在可以划掉了
//   * **glTF 场景**：没有相机，加载进来也看不见
//   * **材质（M6）**：没有视角方向就没有高光，metallic/roughness 无从谈起
//
// ─────────────────────────────────────────────────────────────────────
// 【方向约定：左手系、行向量 —— 这是从现有代码**反推**出来的，不是选的】
//
// 两个事实联立：
//
//   `MakePerspective` 里 `m[2][3] = 1.0f`          ⇒ clip.w = view.z
//                      `m[2][2] = far/(far-near)`、
//                      `m[3][2] = -far*near/(far-near)` ⇒ z 落在 [0,1]
//
//     ⇒ **view 空间的 z 在相机前方为正**（D3D 的左手法则）
//
//   `MakeViewFromZ(d)` 就是 `MakeTranslation(0,0,d)` ⇒ 世界点 z=0 映到 view z=d
//
// 联立得：**相机位于世界 z = -d，朝 +Z 看**。
// 所以 `MakeViewFromZ(2.6)` 的含义是"相机在世界 (0,0,-2.6)"。
//
// 【这里顺带纠正一处会咬人的地方】场景与 cube 探针都把
// `camera_position[2]` 写成 **+2.6 / +2.5**，而按上面的推导相机在 **-2.6**。
// 目前**没有任何着色器读这个字段**（实测 `grep camera_position` 在
// engine/shader/ 里只命中定义），所以它是潜伏的、不是正在发作的。
// 但 M6 的材质一旦用它算高光方向，符号反了的表现是"高光长在背光面"——
// 而那种错误看起来像材质参数调错了，很难归因到相机。
//
// ─────────────────────────────────────────────────────────────────────
// 【为什么是 look-at，而不是"直接给一个 view 矩阵"】
//
// 直接给矩阵的话，"相机在哪"就没有单一答案了。而 `camera_position`
// 迟早要被材质读（高光要用），所以位置必须是**真源**，矩阵由它推出来。
// 反过来（从矩阵反推位置）要求矩阵可逆且约定一致 —— 那是把约束
// 藏进了一个不检查的地方。
// ─────────────────────────────────────────────────────────────────────
// 【三个矩阵都是**按需算**的，不缓存】
//
// 缓存就会出现"改了位置忘了重算"的窗口，而那个 bug 的画面表现是
// "相机停在上一次的位置"—— 与别的问题很难区分。
// 一次 look-at 是几十次浮点乘加，而它每帧只被调一次（生产者侧）。
// ─────────────────────────────────────────────────────────────────────
//
#include "runtime/render/renderer/math.hpp"

#include <cmath>
#include <cstdio>

namespace Daedalus::Renderer
{

class Camera
{
public:
    // 看向 `target`，`up` 是世界空间的上方向。
    //
    // 【为什么参数是裸数组而不是 VEC3 类型】
    // 因为项目里还没有向量类型，而为了一个相机引入一个是**反过来的顺序**：
    // 等第二个、第三个消费者出现时，它的形状才定得下来。现在用数组，
    // 与 `FrameConstants::camera_position` 的形状一致，拷贝是一次 memcpy。
    void SetLookAt(const float position[3], const float target[3], const float up[3])
    {
        float forward[3] = {
            target[0] - position[0], target[1] - position[1], target[2] - position[2]};
        if (!Normalize(forward))
        {
            std::fprintf(stderr,
                         "[camera] SetLookAt: position and target coincide -- the view "
                         "direction is undefined. Keeping the previous orientation.\n");
            return;
        }

        float right[3] = {};
        Cross(up, forward, right);
        if (!Normalize(right))
        {
            // up 与视线平行：此时"上"无从确定。这是经典的万向节情形，
            // 真实的相机控制器会换一个 up；这里只报出来，不猜。
            std::fprintf(stderr,
                         "[camera] SetLookAt: up is parallel to the view direction -- "
                         "the basis is degenerate. Keeping the previous orientation.\n");
            return;
        }

        float true_up[3] = {};
        Cross(forward, right, true_up);

        m_position[0] = position[0];
        m_position[1] = position[1];
        m_position[2] = position[2];

        // 行向量约定：世界点左乘 view 得到 view 空间。
        // 平移那一行是 -dot(axis, eye)，不是 dot —— 符号错了的表现是
        // "相机在物体的另一侧"，而画面**仍然是一个合理的画面**。
        m_view = Identity();
        m_view.m[0][0] = right[0];
        m_view.m[0][1] = true_up[0];
        m_view.m[0][2] = forward[0];
        m_view.m[1][0] = right[1];
        m_view.m[1][1] = true_up[1];
        m_view.m[1][2] = forward[1];
        m_view.m[2][0] = right[2];
        m_view.m[2][1] = true_up[2];
        m_view.m[2][2] = forward[2];
        m_view.m[3][0] = -Dot(right, position);
        m_view.m[3][1] = -Dot(true_up, position);
        m_view.m[3][2] = -Dot(forward, position);
        m_view.m[3][3] = 1.0f;

        m_valid = true;
    }

    // 竖直视场角（弧度）、近平面、远平面。
    void SetPerspective(float fov_y_radians, float near_z, float far_z)
    {
        m_fov_y = fov_y_radians;
        m_near_z = near_z;
        m_far_z = far_z;
    }

    // 宽高比。窗口尺寸变化时调用 —— 忘了调的表现是"拉伸"，
    // 而拉伸在静止画面上不容易被看出来。
    void SetAspect(float aspect)
    {
        m_aspect = aspect;
    }

    // 当前宽高比（P0-A3：resize 之后"投影有没有跟着变"的可观测判据）。
    float GetAspect() const
    {
        return m_aspect;
    }

    // 世界空间里的位置。**这是真源**，矩阵由它推出来。
    const float* GetPosition() const
    {
        return m_position;
    }

    bool IsValid() const
    {
        return m_valid;
    }

    Mat4 GetView() const
    {
        return m_valid ? m_view : Identity();
    }

    Mat4 GetProjection() const
    {
        // 【复用同一个函数，不另写一份】bit 级一致在这里是**判据的一部分**：
        // `--scene` 的验收签名要求接入相机前后逐字节相同。
        // 另写一份实现哪怕公式一样，也可能在最后一位上不同。
        return MakePerspective(m_fov_y, m_aspect, m_near_z, m_far_z);
    }

    Mat4 GetViewProjection() const
    {
        // 乘法顺序与接入前一致（view 在左）。交换顺序在数学上等价、
        // 在浮点上不等价 —— 而这里要的是逐字节相同。
        return Multiply(GetView(), GetProjection());
    }

private:
    // 归一化。返回 false 表示长度为零（方向未定义）。
    static bool Normalize(float v[3])
    {
        const float length_sq = v[0] * v[0] + v[1] * v[1] + v[2] * v[2];
        if (length_sq <= 0.0f)
        {
            return false;
        }
        const float inv = 1.0f / std::sqrt(length_sq);
        v[0] *= inv;
        v[1] *= inv;
        v[2] *= inv;
        return true;
    }

    static void Cross(const float a[3], const float b[3], float out[3])
    {
        out[0] = a[1] * b[2] - a[2] * b[1];
        out[1] = a[2] * b[0] - a[0] * b[2];
        out[2] = a[0] * b[1] - a[1] * b[0];
    }

    static float Dot(const float a[3], const float b[3])
    {
        return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
    }

    float m_position[3]{0.0f, 0.0f, 0.0f};

    // 只有 SetLookAt 成功之后 `m_view` 才有意义。没设置过就返回单位矩阵，
    // 而不是一个全零矩阵 —— 后者会让画面整个消失，而"看不见东西"
    // 是最难归因的症状之一。
    Mat4 m_view = Identity();
    bool m_valid{false};

    float m_fov_y{1.0f};
    float m_aspect{16.0f / 9.0f};
    float m_near_z{0.1f};
    float m_far_z{100.0f};
};

}  // namespace Daedalus::Renderer
