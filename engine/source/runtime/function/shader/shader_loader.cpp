//
// 着色器字节码加载的实现（见头文件的说明）
//
#include "runtime/function/shader/shader_loader.hpp"

#include <cstdio>
#include <cstring>
#include <fstream>

namespace Daedalus::Shader
{

bool LoadShaderBytecode(const char* path, LoadedBytecode& out, std::string& error)
{
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file)
    {
        error = std::string("cannot open '") + path + "'";
        return false;
    }

    const std::streamsize size = file.tellg();
    if (size <= 0)
    {
        error = std::string("'") + path + "' is empty";
        return false;
    }
    file.seekg(0, std::ios::beg);

    out.bytes.resize(static_cast<size_t>(size));
    if (!file.read(reinterpret_cast<char*>(out.bytes.data()), size))
    {
        error = std::string("read failed for '") + path + "'";
        return false;
    }

    if (out.bytes.size() >= 4 &&
        out.bytes[0] == 'D' && out.bytes[1] == 'X' && out.bytes[2] == 'I' && out.bytes[3] == 'L')
    {
        out.format = BytecodeFormat::RawDxil;
        return true;
    }

    // DXC 容器头：magic 'DXBC' + 16 字节哈希 + 版本 + 4 字节容器长度（偏移 24）
    if (out.bytes.size() >= 28 &&
        out.bytes[0] == 'D' && out.bytes[1] == 'X' && out.bytes[2] == 'B' && out.bytes[3] == 'C')
    {
        std::memcpy(&out.container_size, out.bytes.data() + 24, sizeof(uint32_t));
        out.format = BytecodeFormat::DxcContainer;
        return true;
    }

    // SPIR-V：magic 0x07230203，**小端存储**所以字节序是 03 02 23 07。
    //
    // 【为什么按字节而不是读成 uint32 比较】
    // 读成 uint32 会让结果依赖宿主机的字节序 —— 在大端机器上
    // 这个判断会失效，而那种错误只在移植时才暴露。
    // 逐字节比较没有这个问题，而且意图更清楚。
    if (out.bytes.size() >= 4 &&
        out.bytes[0] == 0x03 && out.bytes[1] == 0x02 &&
        out.bytes[2] == 0x23 && out.bytes[3] == 0x07)
    {
        out.format = BytecodeFormat::Spirv;
        return true;
    }

    error = std::string("'") + path +
            "' is neither raw DXIL, a DXC container, nor SPIR-V";
    return false;
}

const char* FormatName(BytecodeFormat format)
{
    switch (format)
    {
        case BytecodeFormat::RawDxil:      return "raw DXIL ('DXIL' magic)";
        case BytecodeFormat::DxcContainer: return "DXC container ('DXBC' magic, -Zi debug info)";
        case BytecodeFormat::Spirv:        return "SPIR-V (magic 0x07230203)";
        case BytecodeFormat::Unknown:      return "unknown";
    }
    return "unknown";
}

} // namespace Daedalus::Shader
