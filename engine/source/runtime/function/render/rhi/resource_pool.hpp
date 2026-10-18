#pragma once
//
// ResourcePool<T> —— 句柄与槽位的对应关系
//
// 【这个类型存在的理由：句柄系统最常见的一类 bug 是悬垂引用】
//
// 设计决策 1 用 Handle{index, generation} 取代引用计数指针，理由之一是
// "generation 让悬垂句柄可检测"。但**光有字段不等于有能力** ——
// 本仓库在 16 轮里一直把 generation 硬编码成 1，于是
//   * 销毁后再用的句柄检测不出来
//   * 槽位永不回收，显存单调增长
//   * MemoryStats::live_*_count 无从统计，--dump-alive-resources 做不出来
//
// 这三件事是同一个洞的三个面：**没有池子。** 这个文件补上它。
//
// ─────────────────────────────────────────────────────────────────────
// 【为什么放在公共层，而不是各自的 backend 目录】
//
// 它与任何图形 API 都无关：纯粹的 vector + 空闲链表 + 世代计数。
// D3D12 与 Vulkan 两个后端都需要它，而且需求完全一样 ——
// 这正是"公共层"的定义。
//
// 放在 d3d12/ 里然后让 Vulkan 再抄一份，会产生两份会分叉的
// 句柄校验逻辑，而分叉的表现是"一个后端能检测出悬垂句柄、另一个不能" ——
// 这类不一致极难归因。
//
// ─────────────────────────────────────────────────────────────────────
// 【generation 从 1 开始，且只增不减】
//
// 两个细节都不能省：
//   * 从 1 开始而不是 0 —— 0 与 Handle 的默认值（"从未分配"）无法区分。
//   * 回收槽位时**递增**而不是重置为 1 —— 否则"槽位 5 的第一代"
//     与"槽位 5 的第二代"会得到相同的句柄，悬垂检测立刻失效。
//     清零是一种看起来很自然的"重置"，但它恰好抹掉了要检测的信息。
//
#include "runtime/function/render/rhi/types.hpp"

#include <cstdint>
#include <utility>
#include <vector>

namespace Daedalus::RHI
{

template <typename T, typename Tag>
class ResourcePool
{
public:
    // 分配一个槽位。index 可能复用已释放的槽位，而 generation 保证
    // 复用后的句柄与旧句柄**不相等**。
    Handle<Tag> Allocate(T&& value)
    {
        uint32_t index = 0;
        if (!m_free_list.empty())
        {
            index = m_free_list.back();
            m_free_list.pop_back();
            m_slots[index] = std::move(value);
            // generation 保持上次递增后的值：它已经与"上一个占用者"不同
        }
        else
        {
            index = static_cast<uint32_t>(m_slots.size());
            m_slots.push_back(std::move(value));
            m_generations.push_back(1);   // 见文件头：从 1 开始
            m_alive.push_back(false);
        }

        m_alive[index] = true;
        ++m_live_count;
        return Handle<Tag>{ index, m_generations[index] };
    }

    // 按句柄取槽位。**句柄不匹配时返回 nullptr 而不是断言崩溃** ——
    // 理由与 GetBufferInfo 一致：失效句柄是上层 bug 的常见形态，
    // 返回一个可检查的结果比直接崩溃更容易定位调用点。
    T* Get(Handle<Tag> handle)
    {
        return const_cast<T*>(static_cast<const ResourcePool*>(this)->Get(handle));
    }

    const T* Get(Handle<Tag> handle) const
    {
        if (!Matches(handle))
        {
            return nullptr;
        }
        return &m_slots[handle.index];
    }

    // 这个句柄是否指向一个活着的槽位。校验 index 与 generation 两项。
    bool Matches(Handle<Tag> handle) const
    {
        const uint32_t index = handle.index;
        if (index >= m_slots.size())
        {
            return false;
        }
        if (!m_alive[index])
        {
            return false;
        }
        return m_generations[index] == handle.generation;
    }

    // 释放槽位，并把条目**移动出来**交给调用方。
    //
    // 【为什么返回条目而不是就地销毁】
    // 因为"标记句柄失效"与"释放底层资源"是两个不同的时刻：
    //   * 上层一旦 Destroy，句柄就应该立刻失效（不能再用）
    //   * 而底层资源必须等 GPU 用完才能真释放
    // 所以这里只做前者，把后者交给调用方 —— D3D12 后端会把它放进
    // 按 frame slot 分槽的退役队列（见 D3D12Device::RetireObject）。
    //
    // 就地销毁会让"GPU 还在读这块显存、而它已经被 Release"成为可能，
    // 那是最经典的一类 use-after-free：不立刻崩，几十帧后才炸。
    //
    // 句柄无效时返回 false，不做任何改动（重复 Destroy 是安全的）。
    bool Release(Handle<Tag> handle, T& out_entry)
    {
        if (!Matches(handle))
        {
            return false;
        }

        const uint32_t index = handle.index;
        out_entry = std::move(m_slots[index]);
        m_alive[index] = false;

        // 递增而不是重置 —— 见文件头。
        // 跳过 0：它保留给"从未分配"，不能成为某个真实句柄的世代。
        ++m_generations[index];
        if (m_generations[index] == 0)
        {
            m_generations[index] = 1;
        }

        m_free_list.push_back(index);
        --m_live_count;
        return true;
    }

    // ── 统计 ─────────────────────────────────────────────────────
    // live_count 是 MemoryStats::live_*_count 的来源。它是**真的**了 ——
    // 在池子存在之前那两个字段只能是 0，而"填一个看起来合理的数字"
    // 会让泄漏检测在不知不觉中失效（见 device.hpp 的说明）。
    uint64_t live_count()   const { return m_live_count; }
    uint32_t slot_count()   const { return static_cast<uint32_t>(m_slots.size()); }
    uint32_t free_count()   const { return static_cast<uint32_t>(m_free_list.size()); }

    // 遍历所有活着的槽位。用于 --dump-alive-resources 与调试输出。
    template <typename Fn>
    void ForEachAlive(Fn&& fn) const
    {
        for (uint32_t i = 0; i < m_slots.size(); ++i)
        {
            if (m_alive[i])
            {
                fn(Handle<Tag>{ i, m_generations[i] }, m_slots[i]);
            }
        }
    }

    void Clear()
    {
        m_slots.clear();
        m_generations.clear();
        m_alive.clear();
        m_free_list.clear();
        m_live_count = 0;
    }

private:
    // 【为什么这些槽位不需要指针稳定性】
    // 本类**不缓存** T* —— 每次 Get 都重新算地址。加一层"缓存指针 +
    // 失效标记"能省几次算术，但要额外维护一个不变量（槽位数组不得重分配），
    // 而那个不变量一旦破了就是悬垂指针。这里的查表成本是几次比较，
    // 换掉它是亏的。
    std::vector<T>           m_slots;
    std::vector<uint32_t>    m_generations;   // 每槽的当前世代
    std::vector<bool>        m_alive;         // 槽位是否被占用
    std::vector<uint32_t>    m_free_list;     // 可复用的下标
    uint64_t                 m_live_count { 0 };
};

} // namespace Daedalus::RHI
