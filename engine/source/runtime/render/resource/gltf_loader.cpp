#include "runtime/render/resource/gltf_loader.hpp"

#include <nlohmann/json.hpp>

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace Daedalus::Resource
{
namespace
{
// 【P4 的可证伪注入】加载时丢掉索引（几何变成顺序三角形）。
// `--content-probe` 断言索引数精确匹配，因此这条注入必红。
// 默认关闭；与仓库其它注入同一纪律：编译期常量、不做环境变量。
constexpr bool kInjectDropIndices = false;

constexpr size_t kMaxFileBytes = 32u * 1024u * 1024u;

void SetError(char* error, size_t error_size, const char* message)
{
    if (error == nullptr || error_size == 0)
    {
        return;
    }
    std::snprintf(error, error_size, "%s", message != nullptr ? message : "unknown error");
}

bool ReadWholeFile(const char* path, std::vector<uint8_t>& out, char* error, size_t error_size)
{
    std::FILE* file = std::fopen(path, "rb");
    if (file == nullptr)
    {
        SetError(error, error_size, "cannot open file");
        return false;
    }
    if (std::fseek(file, 0, SEEK_END) != 0)
    {
        std::fclose(file);
        SetError(error, error_size, "cannot seek file");
        return false;
    }
    const long size = std::ftell(file);
    if (size <= 0 || static_cast<size_t>(size) > kMaxFileBytes)
    {
        std::fclose(file);
        SetError(error, error_size, "file is empty or larger than the 32 MiB limit");
        return false;
    }
    if (std::fseek(file, 0, SEEK_SET) != 0)
    {
        std::fclose(file);
        SetError(error, error_size, "cannot rewind file");
        return false;
    }
    out.resize(static_cast<size_t>(size));
    const size_t read = std::fread(out.data(), 1, out.size(), file);
    std::fclose(file);
    if (read != out.size())
    {
        SetError(error, error_size, "short read");
        return false;
    }
    return true;
}

std::string DirectoryOf(const char* path)
{
    std::string text = path != nullptr ? path : "";
    const size_t slash = text.find_last_of("/\\");
    return slash == std::string::npos ? std::string() : text.substr(0, slash + 1);
}

bool DecodeBase64(const std::string& text, std::vector<uint8_t>& out)
{
    auto value = [](char c) -> int
    {
        if (c >= 'A' && c <= 'Z') return c - 'A';
        if (c >= 'a' && c <= 'z') return c - 'a' + 26;
        if (c >= '0' && c <= '9') return c - '0' + 52;
        if (c == '+') return 62;
        if (c == '/') return 63;
        return -1;
    };

    out.clear();
    out.reserve(text.size() * 3 / 4);
    uint32_t accumulator = 0;
    int bits = 0;
    for (const char c : text)
    {
        if (c == '=' || c == '\n' || c == '\r')
        {
            continue;
        }
        const int v = value(c);
        if (v < 0)
        {
            return false;
        }
        accumulator = (accumulator << 6) | static_cast<uint32_t>(v);
        bits += 6;
        if (bits >= 8)
        {
            bits -= 8;
            out.push_back(static_cast<uint8_t>((accumulator >> bits) & 0xFFu));
        }
    }
    return true;
}

// accessor 的读法：只支持逐分量紧密/带 stride 的布局。
struct AccessorView
{
    const uint8_t* bytes{nullptr};
    size_t byte_stride{0};
    uint32_t count{0};
    uint32_t components{0};
    uint32_t component_size{0};
    uint32_t component_type{0};
    bool normalized{false};
};

bool ReadComponent(const AccessorView& view,
                   uint32_t index,
                   uint32_t component,
                   float& out)
{
    const size_t offset = view.byte_stride * index + view.component_size * component;
    const uint8_t* p = view.bytes + offset;
    switch (view.component_type)
    {
        case 5126:  // FLOAT
        {
            float value = 0.0f;
            std::memcpy(&value, p, sizeof(value));
            out = value;
            return true;
        }
        case 5121:  // UNSIGNED_BYTE
        {
            const float value = static_cast<float>(*p) / (view.normalized ? 255.0f : 1.0f);
            out = value;
            return true;
        }
        case 5123:  // UNSIGNED_SHORT
        {
            uint16_t value = 0;
            std::memcpy(&value, p, sizeof(value));
            out = static_cast<float>(value) / (view.normalized ? 65535.0f : 1.0f);
            return true;
        }
        case 5125:  // UNSIGNED_INT
        {
            uint32_t value = 0;
            std::memcpy(&value, p, sizeof(value));
            out = static_cast<float>(value) / (view.normalized ? 4294967295.0f : 1.0f);
            return true;
        }
        default:
            return false;
    }
}

using Json = nlohmann::json;

bool GetU32(const Json& object, const char* key, uint32_t& out)
{
    if (!object.contains(key) || !object[key].is_number_unsigned())
    {
        return false;
    }
    out = object[key].get<uint32_t>();
    return true;
}
}  // namespace

bool LoadGltfFile(const char* path, GltfAsset& out, char* error, size_t error_size)
{
    out = GltfAsset{};
    if (error != nullptr && error_size > 0)
    {
        error[0] = '\0';
    }
    if (path == nullptr)
    {
        SetError(error, error_size, "path is null");
        return false;
    }

    std::vector<uint8_t> file_bytes;
    if (!ReadWholeFile(path, file_bytes, error, error_size))
    {
        return false;
    }

    Json document;
    try
    {
        document = Json::parse(file_bytes.begin(), file_bytes.end());
    }
    catch (const Json::parse_error& parse_error)
    {
        SetError(error, error_size, parse_error.what());
        return false;
    }
    catch (const std::exception& exception)
    {
        SetError(error, error_size, exception.what());
        return false;
    }

    try
    {
        // ── asset.version ────────────────────────────────────────
        if (!document.contains("asset") || !document["asset"].is_object())
        {
            SetError(error, error_size, "missing asset object");
            return false;
        }
        const Json& asset = document["asset"];
        if (!asset.contains("version") || !asset["version"].is_string())
        {
            SetError(error, error_size, "missing asset.version");
            return false;
        }
        const std::string version = asset["version"].get<std::string>();
        if (version.size() < 1 || version[0] != '2')
        {
            SetError(error, error_size, "only glTF 2.x is supported");
            return false;
        }

        // ── buffers：内嵌 base64 或相对路径外部文件 ───────────────
        std::vector<std::vector<uint8_t>> buffers;
        if (document.contains("buffers"))
        {
            const Json& buffers_json = document["buffers"];
            if (!buffers_json.is_array())
            {
                SetError(error, error_size, "buffers is not an array");
                return false;
            }
            const std::string directory = DirectoryOf(path);
            buffers.resize(buffers_json.size());
            for (size_t i = 0; i < buffers_json.size(); ++i)
            {
                const Json& buffer = buffers_json[i];
                if (!buffer.contains("uri") || !buffer["uri"].is_string())
                {
                    SetError(error, error_size, "external GLB chunk is not supported");
                    return false;
                }
                const std::string uri = buffer["uri"].get<std::string>();
                const std::string prefix = "data:";
                if (uri.compare(0, prefix.size(), prefix) == 0)
                {
                    // `;base64` 在逗号**之前**：data:<mime>;base64,<payload>。
                    const size_t comma = uri.find(',');
                    const bool base64 = uri.find(";base64") != std::string::npos;
                    if (comma == std::string::npos || !base64)
                    {
                        SetError(error, error_size, "only base64 data URIs are supported");
                        return false;
                    }
                    if (!DecodeBase64(uri.substr(comma + 1), buffers[i]))
                    {
                        SetError(error, error_size, "invalid base64 buffer");
                        return false;
                    }
                }
                else
                {
                    const std::string resolved = directory + uri;
                    if (!ReadWholeFile(resolved.c_str(), buffers[i], error, error_size))
                    {
                        return false;
                    }
                }
                if (buffer.contains("byteLength") && buffer["byteLength"].is_number_unsigned())
                {
                    const size_t declared = buffer["byteLength"].get<size_t>();
                    if (declared > buffers[i].size())
                    {
                        SetError(error, error_size, "buffer is shorter than byteLength");
                        return false;
                    }
                }
            }
        }

        // ── bufferViews ──────────────────────────────────────────
        struct BufferView
        {
            uint32_t buffer{0};
            size_t byte_offset{0};
            size_t byte_length{0};
            size_t byte_stride{0};
        };
        std::vector<BufferView> views;
        if (document.contains("bufferViews"))
        {
            const Json& views_json = document["bufferViews"];
            if (!views_json.is_array())
            {
                SetError(error, error_size, "bufferViews is not an array");
                return false;
            }
            views.resize(views_json.size());
            for (size_t i = 0; i < views_json.size(); ++i)
            {
                const Json& view = views_json[i];
                BufferView parsed;
                uint32_t buffer_index = 0;
                uint32_t byte_length = 0;
                if (!GetU32(view, "buffer", buffer_index) ||
                    !GetU32(view, "byteLength", byte_length))
                {
                    SetError(error, error_size, "bufferView is missing buffer/byteLength");
                    return false;
                }
                parsed.buffer = buffer_index;
                parsed.byte_length = byte_length;
                if (view.contains("byteOffset") && view["byteOffset"].is_number_unsigned())
                {
                    parsed.byte_offset = view["byteOffset"].get<size_t>();
                }
                if (view.contains("byteStride") && view["byteStride"].is_number_unsigned())
                {
                    parsed.byte_stride = view["byteStride"].get<size_t>();
                }
                if (parsed.buffer >= buffers.size())
                {
                    SetError(error, error_size, "bufferView references a missing buffer");
                    return false;
                }
                if (parsed.byte_offset + parsed.byte_length > buffers[parsed.buffer].size())
                {
                    SetError(error, error_size, "bufferView is out of bounds");
                    return false;
                }
                views[i] = parsed;
            }
        }

        // ── accessors ────────────────────────────────────────────
        std::vector<AccessorView> accessors;
        if (document.contains("accessors"))
        {
            const Json& accessors_json = document["accessors"];
            if (!accessors_json.is_array())
            {
                SetError(error, error_size, "accessors is not an array");
                return false;
            }
            accessors.resize(accessors_json.size());
            for (size_t i = 0; i < accessors_json.size(); ++i)
            {
                const Json& accessor = accessors_json[i];
                if (accessor.contains("sparse"))
                {
                    SetError(error, error_size, "sparse accessors are not supported");
                    return false;
                }
                uint32_t view_index = 0;
                uint32_t count = 0;
                uint32_t component_type = 0;
                if (!GetU32(accessor, "bufferView", view_index) ||
                    !GetU32(accessor, "count", count) ||
                    !GetU32(accessor, "componentType", component_type))
                {
                    SetError(error, error_size, "accessor is missing bufferView/count/componentType");
                    return false;
                }
                if (view_index >= views.size())
                {
                    SetError(error, error_size, "accessor references a missing bufferView");
                    return false;
                }
                if (!accessor.contains("type") || !accessor["type"].is_string())
                {
                    SetError(error, error_size, "accessor is missing type");
                    return false;
                }
                const std::string type = accessor["type"].get<std::string>();
                uint32_t components = 0;
                if (type == "SCALAR") components = 1;
                else if (type == "VEC2") components = 2;
                else if (type == "VEC3") components = 3;
                else if (type == "VEC4") components = 4;
                else
                {
                    SetError(error, error_size, "unsupported accessor type");
                    return false;
                }

                uint32_t component_size = 0;
                switch (component_type)
                {
                    case 5120: component_size = 1; break;  // BYTE
                    case 5121: component_size = 1; break;  // UNSIGNED_BYTE
                    case 5122: component_size = 2; break;  // SHORT
                    case 5123: component_size = 2; break;  // UNSIGNED_SHORT
                    case 5125: component_size = 4; break;  // UNSIGNED_INT
                    case 5126: component_size = 4; break;  // FLOAT
                    default:
                        SetError(error, error_size, "unsupported accessor componentType");
                        return false;
                }
                if (component_type == 5120 || component_type == 5122)
                {
                    SetError(error, error_size, "signed component types are not supported");
                    return false;
                }

                const BufferView& view = views[view_index];
                size_t byte_offset = 0;
                if (accessor.contains("byteOffset") && accessor["byteOffset"].is_number_unsigned())
                {
                    byte_offset = accessor["byteOffset"].get<size_t>();
                }
                const size_t element_size = static_cast<size_t>(component_size) * components;
                const size_t stride = view.byte_stride != 0 ? view.byte_stride : element_size;
                if (count > 0 && byte_offset + stride * (count - 1) + element_size > view.byte_length)
                {
                    SetError(error, error_size, "accessor is out of the bufferView bounds");
                    return false;
                }

                AccessorView parsed;
                parsed.bytes = buffers[view.buffer].data() + view.byte_offset + byte_offset;
                parsed.byte_stride = stride;
                parsed.count = count;
                parsed.components = components;
                parsed.component_size = component_size;
                parsed.component_type = component_type;
                parsed.normalized =
                    accessor.contains("normalized") && accessor["normalized"].is_boolean() &&
                    accessor["normalized"].get<bool>();
                accessors[i] = parsed;
            }
        }

        // ── meshes / primitives ──────────────────────────────────
        if (!document.contains("meshes") || !document["meshes"].is_array())
        {
            SetError(error, error_size, "missing meshes array");
            return false;
        }
        const Json& meshes_json = document["meshes"];
        out.meshes.resize(meshes_json.size());
        for (size_t mesh_index = 0; mesh_index < meshes_json.size(); ++mesh_index)
        {
            const Json& mesh = meshes_json[mesh_index];
            if (!mesh.contains("primitives") || !mesh["primitives"].is_array())
            {
                SetError(error, error_size, "mesh is missing primitives");
                return false;
            }
            GltfMesh parsed_mesh;
            parsed_mesh.first_primitive = static_cast<uint32_t>(out.primitives.size());
            const Json& primitives = mesh["primitives"];
            for (size_t i = 0; i < primitives.size(); ++i)
            {
                const Json& primitive = primitives[i];
                if (primitive.contains("mode") && primitive["mode"].is_number_unsigned() &&
                    primitive["mode"].get<uint32_t>() != 4)
                {
                    SetError(error, error_size, "only TRIANGLES primitives are supported");
                    return false;
                }
                if (!primitive.contains("attributes") || !primitive["attributes"].is_object())
                {
                    SetError(error, error_size, "primitive is missing attributes");
                    return false;
                }
                const Json& attributes = primitive["attributes"];
                if (!attributes.contains("POSITION") || !attributes["POSITION"].is_number_unsigned())
                {
                    SetError(error, error_size, "primitive is missing POSITION");
                    return false;
                }
                const uint32_t position_accessor = attributes["POSITION"].get<uint32_t>();
                if (position_accessor >= accessors.size())
                {
                    SetError(error, error_size, "POSITION accessor is out of range");
                    return false;
                }
                const AccessorView& positions = accessors[position_accessor];
                if (positions.components != 3 || positions.component_type != 5126)
                {
                    SetError(error, error_size, "only float VEC3 POSITION is supported");
                    return false;
                }

                GltfPrimitive parsed_primitive;
                parsed_primitive.vertex_count = positions.count;
                parsed_primitive.positions.resize(static_cast<size_t>(positions.count) * 3);
                for (uint32_t v = 0; v < positions.count; ++v)
                {
                    for (uint32_t c = 0; c < 3; ++c)
                    {
                        ReadComponent(positions, v, c, parsed_primitive.positions[v * 3 + c]);
                    }
                }

                if (attributes.contains("NORMAL") && attributes["NORMAL"].is_number_unsigned())
                {
                    const uint32_t normal_accessor = attributes["NORMAL"].get<uint32_t>();
                    if (normal_accessor >= accessors.size())
                    {
                        SetError(error, error_size, "NORMAL accessor is out of range");
                        return false;
                    }
                    const AccessorView& normals = accessors[normal_accessor];
                    if (normals.components != 3 || normals.component_type != 5126 ||
                        normals.count != positions.count)
                    {
                        SetError(error, error_size, "only float VEC3 NORMAL with matching count is supported");
                        return false;
                    }
                    parsed_primitive.normals.resize(static_cast<size_t>(normals.count) * 3);
                    for (uint32_t v = 0; v < normals.count; ++v)
                    {
                        for (uint32_t c = 0; c < 3; ++c)
                        {
                            ReadComponent(normals, v, c, parsed_primitive.normals[v * 3 + c]);
                        }
                    }
                }

                if (attributes.contains("COLOR_0") && attributes["COLOR_0"].is_number_unsigned())
                {
                    const uint32_t color_accessor = attributes["COLOR_0"].get<uint32_t>();
                    if (color_accessor >= accessors.size())
                    {
                        SetError(error, error_size, "COLOR_0 accessor is out of range");
                        return false;
                    }
                    const AccessorView& colors = accessors[color_accessor];
                    if ((colors.components != 4 && colors.components != 3) ||
                        colors.count != positions.count)
                    {
                        SetError(error, error_size, "COLOR_0 must be VEC3/VEC4 with matching count");
                        return false;
                    }
                    parsed_primitive.colors.resize(static_cast<size_t>(colors.count) * 4, 1.0f);
                    for (uint32_t v = 0; v < colors.count; ++v)
                    {
                        for (uint32_t c = 0; c < colors.components; ++c)
                        {
                            ReadComponent(colors, v, c, parsed_primitive.colors[v * 4 + c]);
                        }
                    }
                }

                if (primitive.contains("indices") && primitive["indices"].is_number_unsigned())
                {
                    const uint32_t index_accessor = primitive["indices"].get<uint32_t>();
                    if (index_accessor >= accessors.size())
                    {
                        SetError(error, error_size, "indices accessor is out of range");
                        return false;
                    }
                    const AccessorView& indices = accessors[index_accessor];
                    if (indices.components != 1 ||
                        (indices.component_type != 5123 && indices.component_type != 5125))
                    {
                        SetError(error, error_size, "only u16/u32 indices are supported");
                        return false;
                    }
                    if (!kInjectDropIndices)
                    {
                        parsed_primitive.indices.resize(indices.count);
                        for (uint32_t i2 = 0; i2 < indices.count; ++i2)
                        {
                            float value = 0.0f;
                            ReadComponent(indices, i2, 0, value);
                            parsed_primitive.indices[i2] = static_cast<uint32_t>(value);
                        }
                    }
                }

                out.primitives.push_back(std::move(parsed_primitive));
                ++parsed_mesh.primitive_count;
            }
            out.meshes[mesh_index] = parsed_mesh;
        }

        // ── nodes / scenes ───────────────────────────────────────
        if (document.contains("nodes"))
        {
            const Json& nodes_json = document["nodes"];
            if (!nodes_json.is_array())
            {
                SetError(error, error_size, "nodes is not an array");
                return false;
            }
            out.nodes.resize(nodes_json.size());
            for (size_t i = 0; i < nodes_json.size(); ++i)
            {
                const Json& node = nodes_json[i];
                if (node.contains("matrix"))
                {
                    SetError(error, error_size, "node.matrix is not supported (use TRS)");
                    return false;
                }
                if (node.contains("children"))
                {
                    SetError(error, error_size, "node hierarchy is not supported");
                    return false;
                }
                if (node.contains("skin"))
                {
                    SetError(error, error_size, "skins are not supported");
                    return false;
                }
                GltfNode parsed;
                if (node.contains("mesh") && node["mesh"].is_number_unsigned())
                {
                    parsed.mesh = node["mesh"].get<uint32_t>();
                    if (parsed.mesh >= out.meshes.size())
                    {
                        SetError(error, error_size, "node references a missing mesh");
                        return false;
                    }
                }
                if (node.contains("translation") && node["translation"].is_array() &&
                    node["translation"].size() == 3)
                {
                    for (size_t c = 0; c < 3; ++c)
                    {
                        parsed.translation[c] = node["translation"][c].get<float>();
                    }
                }
                if (node.contains("rotation") && node["rotation"].is_array() &&
                    node["rotation"].size() == 4)
                {
                    for (size_t c = 0; c < 4; ++c)
                    {
                        parsed.rotation[c] = node["rotation"][c].get<float>();
                    }
                }
                if (node.contains("scale") && node["scale"].is_array() && node["scale"].size() == 3)
                {
                    for (size_t c = 0; c < 3; ++c)
                    {
                        parsed.scale[c] = node["scale"][c].get<float>();
                    }
                }
                out.nodes[i] = parsed;
            }
        }

        if (!document.contains("scenes") || !document["scenes"].is_array())
        {
            SetError(error, error_size, "missing scenes array");
            return false;
        }
        const Json& scenes = document["scenes"];
        if (scenes.size() != 1)
        {
            SetError(error, error_size, "exactly one scene is supported");
            return false;
        }
        if (!scenes[0].contains("nodes") || !scenes[0]["nodes"].is_array())
        {
            SetError(error, error_size, "scene has no nodes");
            return false;
        }
        for (const Json& root : scenes[0]["nodes"])
        {
            if (!root.is_number_unsigned())
            {
                SetError(error, error_size, "scene node index is not an unsigned integer");
                return false;
            }
            const uint32_t index = root.get<uint32_t>();
            if (index >= out.nodes.size())
            {
                SetError(error, error_size, "scene references a missing node");
                return false;
            }
            out.roots.push_back(index);
        }
    }
    catch (const std::exception& exception)
    {
        SetError(error, error_size, exception.what());
        return false;
    }

    return true;
}

}  // namespace Daedalus::Resource
