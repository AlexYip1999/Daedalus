//
// 着色器字节码加载（进程内共享工具）
//
// 从 shader_probe.cpp 提取出来，因为 M3 的三角形探针也需要它。
// 提取的理由不是"避免重复代码"，而是"避免两份会分叉的格式判断" ——
// 解析 DXC 容器格式的代码如果抄两份，将来只改一份就会得到
// "探针能过、真渲染不能过"这种最难查的不一致。
//
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace Daedalus::Shader
{

// 着色器产物格式。实测三种都可能出现：
//   裸 DXIL      magic 'DXIL'（不加调试信息时）
//   DXC 容器     magic 'DXBC'，偏移 24 处是容器长度（加 -Zi 时）
//   SPIR-V       magic 0x07230203（小端字节序 03 02 23 07）
// 只认一种会让管线在换编译参数后莫名失效。
//
// 【SPIR-V 是给 Vulkan 后端的】
// 同一份 HLSL 用 `dxc -spirv` 能编出 SPIR-V（见 CMakeLists 的
// acorn_compile_spirv）。所以两个后端共用一份着色器源码 ——
// 这一点对"证伪抽象边界"很重要：如果两个后端要两份源码，
// "着色器接口是否中立"这个问题就被绕过去了。
//
// 【为什么在这里识别而不是按扩展名判断】
// 本模块的契约是"读文件并**按内容**识别格式"。加一条"看扩展名
// 是不是 .spv"会破坏那条契约，而两份判断迟早不一致 ——
// 正是本文件顶部警告过的那类分叉。
enum class BytecodeFormat
{
    Unknown,
    RawDxil,
    DxcContainer,
    Spirv,
};

struct LoadedBytecode
{
    std::vector<uint8_t> bytes;
    BytecodeFormat       format { BytecodeFormat::Unknown };
    uint32_t             container_size { 0 };
};

// 读文件并识别容器格式。失败时 error 非空。
bool LoadShaderBytecode(const char* path, LoadedBytecode& out, std::string& error);

// 把 bytecode 交给 RHI 创建着色器句柄所需的 stage/format 描述。
// 单独一个函数是为了让"格式识别"与"创建"两件事解耦 ——
// 前者是文件格式问题，后者是 RHI 问题。
const char* FormatName(BytecodeFormat format);

} // namespace Daedalus::Shader
