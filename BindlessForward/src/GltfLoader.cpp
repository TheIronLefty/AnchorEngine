#include "Model.h"

#define CGLTF_IMPLEMENTATION
#include "cgltf.h"

#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"

#include <algorithm>
#include <cfloat>
#include <climits>
#include <cmath>
#include <fstream>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace procedural
{
namespace
{
struct CgltfDeleter
{
    void operator()(cgltf_data* p) const noexcept
    {
        if (p)
            cgltf_free(p);
    }
};
using CgltfPtr = std::unique_ptr<cgltf_data, CgltfDeleter>;

bool ReadFileBytes(const std::filesystem::path& path, std::vector<uint8_t>& bytes)
{
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file)
        return false;
    const std::streamoff size = file.tellg();
    if (size <= 0 || static_cast<uint64_t>(size) > static_cast<uint64_t>(INT_MAX))
        return false;
    bytes.resize(static_cast<size_t>(size));
    file.seekg(0, std::ios::beg);
    return static_cast<bool>(file.read(reinterpret_cast<char*>(bytes.data()), size));
}

int Base64Value(char c)
{
    if (c >= 'A' && c <= 'Z')
        return c - 'A';
    if (c >= 'a' && c <= 'z')
        return c - 'a' + 26;
    if (c >= '0' && c <= '9')
        return c - '0' + 52;
    if (c == '+')
        return 62;
    if (c == '/')
        return 63;
    return -1;
}

bool DecodeDataUri(const std::string& uri, std::vector<uint8_t>& bytes)
{
    if (uri.rfind("data:", 0) != 0)
        return false;
    const size_t comma = uri.find(',');
    if (comma == std::string::npos || uri.substr(0, comma).find(";base64") == std::string::npos)
        return false;

    uint32_t accumulator = 0;
    int bits = 0;
    for (size_t i = comma + 1; i < uri.size(); ++i)
    {
        const char c = uri[i];
        if (c == '=')
            break;
        if (c == '\r' || c == '\n' || c == ' ' || c == '\t')
            continue;
        const int value = Base64Value(c);
        if (value < 0)
            return false;
        accumulator = (accumulator << 6) | static_cast<uint32_t>(value);
        bits += 6;
        if (bits >= 8)
        {
            bits -= 8;
            bytes.push_back(static_cast<uint8_t>((accumulator >> bits) & 0xFFu));
        }
    }
    return !bytes.empty();
}

bool DecodeImage(const cgltf_image* image, const std::filesystem::path& gltfPath, bool srgb, TextureData& out,
                 std::string& error)
{
    std::vector<uint8_t> fileBytes;
    const uint8_t* encoded = nullptr;
    size_t encodedSize = 0;

    if (image->buffer_view)
    {
        encoded = cgltf_buffer_view_data(image->buffer_view);
        encodedSize = image->buffer_view->size;
        if (!encoded || encodedSize == 0)
        {
            error = "An embedded glTF image has an invalid or unloaded bufferView.";
            return false;
        }
    }
    else if (image->uri)
    {
        const std::string uri = image->uri;
        if (uri.rfind("data:", 0) == 0)
        {
            if (!DecodeDataUri(uri, fileBytes))
            {
                error = "Only base64 data-URI images are supported.";
                return false;
            }
        }
        else
        {
            std::string decodedUri = uri;
            cgltf_decode_uri(decodedUri.data());
            const std::filesystem::path imagePath =
                gltfPath.parent_path() / std::filesystem::u8path(decodedUri);
            if (!ReadFileBytes(imagePath, fileBytes))
            {
                error = "Could not read texture image: " + imagePath.u8string();
                return false;
            }
        }
        encoded = fileBytes.data();
        encodedSize = fileBytes.size();
    }
    else
    {
        error = "A glTF image has neither a URI nor an embedded bufferView.";
        return false;
    }

    if (!encoded || encodedSize == 0 || encodedSize > static_cast<size_t>(INT_MAX))
    {
        error = "A glTF image is empty or too large to decode.";
        return false;
    }

    int width = 0, height = 0, sourceChannels = 0;
    stbi_uc* rgba = stbi_load_from_memory(encoded, static_cast<int>(encodedSize), &width, &height,
                                          &sourceChannels, STBI_rgb_alpha);
    if (!rgba || width <= 0 || height <= 0)
    {
        error = "Image decode failed";
        if (image->uri)
            error += std::string(": ") + image->uri;
        if (const char* reason = stbi_failure_reason())
            error += std::string(" (") + reason + ")";
        if (rgba)
            stbi_image_free(rgba);
        return false;
    }

    const uint64_t pixelCount = static_cast<uint64_t>(width) * static_cast<uint64_t>(height);
    if (pixelCount > static_cast<uint64_t>(SIZE_MAX / sizeof(uint32_t)))
    {
        stbi_image_free(rgba);
        error = "Decoded image dimensions overflow addressable memory.";
        return false;
    }

    out.width = static_cast<uint32_t>(width);
    out.height = static_cast<uint32_t>(height);
    out.srgb = srgb;
    out.pixels.resize(static_cast<size_t>(pixelCount));
    for (size_t i = 0; i < out.pixels.size(); ++i)
    {
        const uint32_t r = rgba[i * 4 + 0];
        const uint32_t g = rgba[i * 4 + 1];
        const uint32_t b = rgba[i * 4 + 2];
        const uint32_t a = rgba[i * 4 + 3];
        out.pixels[i] = r | (g << 8) | (b << 16) | (a << 24);
    }
    stbi_image_free(rgba);
    return true;
}

const cgltf_accessor* FindAttribute(const cgltf_primitive& primitive, cgltf_attribute_type type,
                                    int index = 0)
{
    for (cgltf_size i = 0; i < primitive.attributes_count; ++i)
    {
        const cgltf_attribute& a = primitive.attributes[i];
        if (a.type == type && a.index == index)
            return a.data;
    }
    return nullptr;
}

bool UnpackFloatAccessor(const cgltf_accessor* accessor, cgltf_type expectedType, std::vector<float>& values,
                         const char* label, std::string& error)
{
    if (!accessor || accessor->type != expectedType)
    {
        error = std::string("Missing or invalid glTF ") + label + " accessor.";
        return false;
    }
    const cgltf_size components = cgltf_num_components(accessor->type);
    if (accessor->count == 0 || accessor->count > SIZE_MAX / components)
    {
        error = std::string("Invalid glTF ") + label + " accessor size.";
        return false;
    }
    values.resize(static_cast<size_t>(accessor->count * components));
    const cgltf_size unpacked = cgltf_accessor_unpack_floats(accessor, values.data(), values.size());
    if (unpacked != values.size())
    {
        error = std::string("Could not unpack glTF ") + label + " accessor (sparse/invalid data).";
        return false;
    }
    return true;
}

void GenerateNormals(MeshData& mesh)
{
    std::vector<DirectX::XMFLOAT3> accum(mesh.vertices.size(), DirectX::XMFLOAT3{0, 0, 0});
    for (size_t i = 0; i + 2 < mesh.indices.size(); i += 3)
    {
        const uint32_t ia = mesh.indices[i + 0];
        const uint32_t ib = mesh.indices[i + 1];
        const uint32_t ic = mesh.indices[i + 2];
        const auto& a = mesh.vertices[ia].pos;
        const auto& b = mesh.vertices[ib].pos;
        const auto& c = mesh.vertices[ic].pos;
        const DirectX::XMVECTOR n =
            DirectX::XMVector3Cross(DirectX::XMLoadFloat3(&b) - DirectX::XMLoadFloat3(&a),
                                    DirectX::XMLoadFloat3(&c) - DirectX::XMLoadFloat3(&a));
        DirectX::XMFLOAT3 fn;
        DirectX::XMStoreFloat3(&fn, n);
        for (uint32_t index : {ia, ib, ic})
        {
            accum[index].x += fn.x;
            accum[index].y += fn.y;
            accum[index].z += fn.z;
        }
    }
    for (size_t i = 0; i < mesh.vertices.size(); ++i)
    {
        DirectX::XMFLOAT3 n = accum[i];
        const DirectX::XMVECTOR v = DirectX::XMVector3LengthSq(DirectX::XMLoadFloat3(&n));
        if (DirectX::XMVectorGetX(v) < 1e-20f)
            n = {0, 1, 0};
        else
            DirectX::XMStoreFloat3(&n, DirectX::XMVector3Normalize(DirectX::XMLoadFloat3(&n)));
        mesh.vertices[i].SetNormal(n);
    }
}

bool BuildPrimitive(const cgltf_primitive& primitive, MeshData& mesh, std::string& error)
{
    if (primitive.has_draco_mesh_compression)
    {
        error = "KHR_draco_mesh_compression is not supported by this importer.";
        return false;
    }
    if (primitive.type != cgltf_primitive_type_triangles &&
        primitive.type != cgltf_primitive_type_triangle_strip &&
        primitive.type != cgltf_primitive_type_triangle_fan)
    {
        error = "Only glTF triangle, triangle-strip and triangle-fan primitives are supported.";
        return false;
    }

    const cgltf_accessor* positions = FindAttribute(primitive, cgltf_attribute_type_position);
    const cgltf_accessor* normals = FindAttribute(primitive, cgltf_attribute_type_normal);
    const cgltf_accessor* texcoords = FindAttribute(primitive, cgltf_attribute_type_texcoord, 0);

    std::vector<float> p, n, uv;
    if (!UnpackFloatAccessor(positions, cgltf_type_vec3, p, "POSITION", error))
        return false;
    if (normals && !UnpackFloatAccessor(normals, cgltf_type_vec3, n, "NORMAL", error))
        return false;
    if (texcoords && !UnpackFloatAccessor(texcoords, cgltf_type_vec2, uv, "TEXCOORD_0", error))
        return false;

    const size_t vertexCount = static_cast<size_t>(positions->count);
    if ((normals && normals->count != positions->count) ||
        (texcoords && texcoords->count != positions->count))
    {
        error = "glTF primitive attribute counts do not match POSITION.";
        return false;
    }
    mesh.vertices.reserve(vertexCount);
    for (size_t i = 0; i < vertexCount; ++i)
    {
        DirectX::XMFLOAT3 pos = {p[i * 3 + 0], p[i * 3 + 1], -p[i * 3 + 2]};
        DirectX::XMFLOAT3 normal = {0, 0, 0};
        if (normals)
        {
            normal = {n[i * 3 + 0], n[i * 3 + 1], -n[i * 3 + 2]};
            const DirectX::XMVECTOR lengthSq = DirectX::XMVector3LengthSq(DirectX::XMLoadFloat3(&normal));
            if (DirectX::XMVectorGetX(lengthSq) > 1e-20f)
                DirectX::XMStoreFloat3(&normal, DirectX::XMVector3Normalize(DirectX::XMLoadFloat3(&normal)));
            else
                normal = {0, 1, 0};
        }
        const DirectX::XMFLOAT2 tex =
            texcoords ? DirectX::XMFLOAT2{uv[i * 2 + 0], uv[i * 2 + 1]} : DirectX::XMFLOAT2{0, 0};
        mesh.vertices.emplace_back(pos, normal, tex);
    }

    std::vector<uint32_t> sourceIndices;
    if (primitive.indices)
    {
        const cgltf_accessor* accessor = primitive.indices;
        if (accessor->type != cgltf_type_scalar)
        {
            error = "glTF primitive index accessor must be SCALAR.";
            return false;
        }
        sourceIndices.resize(static_cast<size_t>(accessor->count));
        if (accessor->is_sparse)
        {
            std::vector<float> unpacked(sourceIndices.size());
            if (cgltf_accessor_unpack_floats(accessor, unpacked.data(), unpacked.size()) != unpacked.size())
            {
                error = "Could not unpack sparse glTF indices.";
                return false;
            }
            for (size_t i = 0; i < unpacked.size(); ++i)
            {
                if (unpacked[i] < 0.0f || unpacked[i] > static_cast<float>(UINT32_MAX))
                {
                    error = "glTF index value is out of range.";
                    return false;
                }
                sourceIndices[i] = static_cast<uint32_t>(unpacked[i]);
            }
        }
        else if (cgltf_accessor_unpack_indices(accessor, sourceIndices.data(), sizeof(uint32_t),
                                               sourceIndices.size()) != sourceIndices.size())
        {
            error = "Could not unpack glTF primitive indices.";
            return false;
        }
    }
    else
    {
        sourceIndices.resize(vertexCount);
        for (size_t i = 0; i < vertexCount; ++i)
            sourceIndices[i] = static_cast<uint32_t>(i);
    }

    auto emitTriangle = [&](uint32_t a, uint32_t b, uint32_t c) -> bool
    {
        if (a >= vertexCount || b >= vertexCount || c >= vertexCount)
        {
            error = "glTF primitive contains an out-of-range vertex index.";
            return false;
        }
        // glTF is right-handed. The importer reflects Z into the renderer's
        // left-handed space, so reverse winding to preserve front faces.
        mesh.indices.insert(mesh.indices.end(), {a, c, b});
        return true;
    };

    if (primitive.type == cgltf_primitive_type_triangles)
    {
        if ((sourceIndices.size() % 3) != 0)
        {
            error = "glTF TRIANGLES index count is not divisible by three.";
            return false;
        }
        for (size_t i = 0; i < sourceIndices.size(); i += 3)
            if (!emitTriangle(sourceIndices[i], sourceIndices[i + 1], sourceIndices[i + 2]))
                return false;
    }
    else if (primitive.type == cgltf_primitive_type_triangle_strip)
    {
        for (size_t i = 2; i < sourceIndices.size(); ++i)
        {
            const uint32_t a = (i & 1) ? sourceIndices[i - 1] : sourceIndices[i - 2];
            const uint32_t b = (i & 1) ? sourceIndices[i - 2] : sourceIndices[i - 1];
            if (!emitTriangle(a, b, sourceIndices[i]))
                return false;
        }
    }
    else
    {
        for (size_t i = 2; i < sourceIndices.size(); ++i)
            if (!emitTriangle(sourceIndices[0], sourceIndices[i - 1], sourceIndices[i]))
                return false;
    }

    if (mesh.vertices.empty() || mesh.indices.empty())
    {
        error = "glTF primitive contains no triangle geometry.";
        return false;
    }
    if (!normals)
        GenerateNormals(mesh);

    meshopt_optimizeVertexCache(mesh.indices.data(), mesh.indices.data(), mesh.indices.size(),
                                mesh.vertices.size());
    const size_t optimizedCount =
        meshopt_optimizeVertexFetch(mesh.vertices.data(), mesh.indices.data(), mesh.indices.size(),
                                    mesh.vertices.data(), mesh.vertices.size(), sizeof(Vertex));
    mesh.vertices.resize(optimizedCount);
    return true;
}

DirectX::XMFLOAT4X4 ConvertNodeWorld(const cgltf_node* node)
{
    // cgltf returns a column-major RH matrix. Transpose it for DirectX row-vector
    // convention, then conjugate by Z reflection (C * M * C) for RH -> LH.
    float m[16] = {};
    cgltf_node_transform_world(node, m);
    DirectX::XMFLOAT4X4 result = {};
    for (int r = 0; r < 4; ++r)
    {
        for (int c = 0; c < 4; ++c)
        {
            float value = m[r * 4 + c];
            if (r == 2)
                value = -value;
            if (c == 2)
                value = -value;
            result.m[r][c] = value;
        }
    }
    return result;
}

void FitModelToTwoUnits(ModelData& model)
{
    if (model.nodes.empty())
        return;
    DirectX::XMFLOAT3 mn = {FLT_MAX, FLT_MAX, FLT_MAX};
    DirectX::XMFLOAT3 mx = {-FLT_MAX, -FLT_MAX, -FLT_MAX};
    for (const NodeData& node : model.nodes)
    {
        if (node.mesh < 0 || static_cast<size_t>(node.mesh) >= model.meshes.size())
            continue;
        const MeshData& mesh = model.meshes[node.mesh];
        const DirectX::XMMATRIX world = DirectX::XMLoadFloat4x4(&node.world);
        for (const Vertex& vertex : mesh.vertices)
        {
            const DirectX::XMVECTOR p =
                DirectX::XMVector3TransformCoord(DirectX::XMLoadFloat3(&vertex.pos), world);
            DirectX::XMFLOAT3 wp;
            DirectX::XMStoreFloat3(&wp, p);
            mn.x = std::min(mn.x, wp.x);
            mn.y = std::min(mn.y, wp.y);
            mn.z = std::min(mn.z, wp.z);
            mx.x = std::max(mx.x, wp.x);
            mx.y = std::max(mx.y, wp.y);
            mx.z = std::max(mx.z, wp.z);
        }
    }
    if (mn.x == FLT_MAX)
        return;
    const float height = std::max(mx.y - mn.y, 1e-6f);
    const float scale = 2.0f / height;
    const float centerX = 0.5f * (mn.x + mx.x);
    const float centerZ = 0.5f * (mn.z + mx.z);
    const DirectX::XMMATRIX fit =
        DirectX::XMMatrixScaling(scale, scale, scale) *
        DirectX::XMMatrixTranslation(-centerX * scale, -mn.y * scale, -centerZ * scale);
    for (NodeData& node : model.nodes)
    {
        const DirectX::XMMATRIX world = DirectX::XMLoadFloat4x4(&node.world) * fit;
        DirectX::XMStoreFloat4x4(&node.world, world);
    }
}
} // namespace

bool LoadGltf(const std::filesystem::path& path, ModelData& out, std::string* error)
{
    auto fail = [&](const std::string& message)
    {
        if (error)
            *error = message;
        out = {};
        return false;
    };

    const std::string pathUtf8 = path.u8string();
    cgltf_options options = {};
    cgltf_data* rawData = nullptr;
    const cgltf_result parsed = cgltf_parse_file(&options, pathUtf8.c_str(), &rawData);
    if (parsed != cgltf_result_success || !rawData)
        return fail("Could not parse glTF/GLB file (cgltf error " + std::to_string(static_cast<int>(parsed)) +
                    ").");
    CgltfPtr data(rawData);

    const cgltf_result buffers = cgltf_load_buffers(&options, data.get(), pathUtf8.c_str());
    if (buffers != cgltf_result_success)
        return fail("Could not load glTF buffer data (cgltf error " +
                    std::to_string(static_cast<int>(buffers)) + ").");
    if (cgltf_validate(data.get()) != cgltf_result_success)
        return fail("The glTF asset failed cgltf validation.");

    try
    {
        ModelData result;
        // glTF's implicit material is the default PBR material.
        result.materials.emplace_back();

        std::unordered_map<const cgltf_texture*, int> srgbTextureCache;
        std::unordered_map<const cgltf_texture*, int> linearTextureCache;
        auto appendTexture = [&](const cgltf_texture_view& view, bool srgb) -> int
        {
            if (!view.texture)
                return -1;
            if (view.texcoord != 0)
                throw std::runtime_error(
                    "This renderer currently supports material textures using TEXCOORD_0 only.");
            if (view.has_transform)
                throw std::runtime_error(
                    "KHR_texture_transform is not implemented yet; export textures without texture transforms.");
            auto& cache = srgb ? srgbTextureCache : linearTextureCache;
            const auto found = cache.find(view.texture);
            if (found != cache.end())
                return found->second;
            const cgltf_image* image = view.texture->image;
            if (!image && view.texture->basisu_image)
                throw std::runtime_error(
                    "KTX2/Basis Universal textures are not supported yet; use PNG or JPEG textures.");
            if (!image)
                throw std::runtime_error("A glTF texture has no decodable image source.");
            TextureData texture;
            std::string imageError;
            if (!DecodeImage(image, path, srgb, texture, imageError))
                throw std::runtime_error(imageError);
            const int index = static_cast<int>(result.textures.size());
            result.textures.push_back(std::move(texture));
            cache.emplace(view.texture, index);
            return index;
        };

        std::unordered_map<const cgltf_material*, int> materialMap;
        for (cgltf_size i = 0; i < data->materials_count; ++i)
        {
            const cgltf_material& src = data->materials[i];
            MaterialData dst;
            if (src.name)
                dst.name = src.name;
            if (src.has_pbr_metallic_roughness)
            {
                dst.baseColorFactor = {src.pbr_metallic_roughness.base_color_factor[0],
                                       src.pbr_metallic_roughness.base_color_factor[1],
                                       src.pbr_metallic_roughness.base_color_factor[2],
                                       src.pbr_metallic_roughness.base_color_factor[3]};
                dst.metallicFactor = src.pbr_metallic_roughness.metallic_factor;
                dst.roughnessFactor = src.pbr_metallic_roughness.roughness_factor;
                dst.baseColorTexture = appendTexture(src.pbr_metallic_roughness.base_color_texture, true);
                dst.metallicRoughnessTexture =
                    appendTexture(src.pbr_metallic_roughness.metallic_roughness_texture, false);
            }
            dst.normalTexture = appendTexture(src.normal_texture, false);
            dst.normalScale = src.normal_texture.scale;
            dst.emissiveTexture = appendTexture(src.emissive_texture, true);
            dst.emissiveFactor = {src.emissive_factor[0], src.emissive_factor[1], src.emissive_factor[2]};
            dst.occlusionTexture = appendTexture(src.occlusion_texture, false);
            dst.occlusionStrength = src.occlusion_texture.scale;
            dst.alphaCutoff = src.alpha_cutoff;
            dst.alphaMode = src.alpha_mode == cgltf_alpha_mode_mask
                                ? MaterialAlphaMode::Mask
                                : (src.alpha_mode == cgltf_alpha_mode_blend ? MaterialAlphaMode::Blend
                                                                            : MaterialAlphaMode::Opaque);
            const int index = static_cast<int>(result.materials.size());
            result.materials.push_back(dst);
            materialMap.emplace(&src, index);
        }

        struct PrimitiveRef
        {
            int mesh = -1;
            int material = 0;
        };
        std::unordered_map<const cgltf_mesh*, std::vector<PrimitiveRef>> meshCache;
        auto importMesh = [&](const cgltf_mesh* srcMesh) -> const std::vector<PrimitiveRef>&
        {
            const auto existing = meshCache.find(srcMesh);
            if (existing != meshCache.end())
                return existing->second;
            std::vector<PrimitiveRef> refs;
            refs.reserve(srcMesh->primitives_count);
            for (cgltf_size p = 0; p < srcMesh->primitives_count; ++p)
            {
                const cgltf_primitive& primitive = srcMesh->primitives[p];
                MeshData mesh;
                std::string primitiveError;
                if (!BuildPrimitive(primitive, mesh, primitiveError))
                    throw std::runtime_error(primitiveError);
                const int meshIndex = static_cast<int>(result.meshes.size());
                result.meshes.push_back(std::move(mesh));
                int materialIndex = 0;
                if (primitive.material)
                {
                    const auto it = materialMap.find(primitive.material);
                    if (it == materialMap.end())
                        throw std::runtime_error("A glTF primitive references an unknown material.");
                    materialIndex = it->second;
                }
                refs.push_back({meshIndex, materialIndex});
            }
            return meshCache.emplace(srcMesh, std::move(refs)).first->second;
        };

        std::function<void(const cgltf_node*)> visitNode = [&](const cgltf_node* node)
        {
            if (!node)
                return;
            const DirectX::XMFLOAT4X4 world = ConvertNodeWorld(node);
            if (node->mesh)
            {
                const std::vector<PrimitiveRef>& primitives = importMesh(node->mesh);
                for (const PrimitiveRef& primitive : primitives)
                {
                    NodeData n{};
                    n.mesh = primitive.mesh;
                    n.material = primitive.material;
                    n.world = world;
                    result.nodes.push_back(n);
                }
            }
            for (cgltf_size i = 0; i < node->children_count; ++i)
                visitNode(node->children[i]);
        };

        const cgltf_scene* scene = data->scene;
        if (!scene && data->scenes_count)
            scene = &data->scenes[0];
        if (scene)
        {
            for (cgltf_size i = 0; i < scene->nodes_count; ++i)
                visitNode(scene->nodes[i]);
        }
        else
        {
            // Some exporters omit the scenes array. Traverse root nodes in that case.
            for (cgltf_size i = 0; i < data->nodes_count; ++i)
                if (!data->nodes[i].parent)
                    visitNode(&data->nodes[i]);
        }

        if (result.meshes.empty() || result.nodes.empty())
            return fail("The selected glTF scene contains no supported triangle meshes.");

        // Keep the familiar import framing used by the old OBJ path: center X/Z,
        // put the bottom at Y=0, and scale the asset to about two world units high.
        FitModelToTwoUnits(result);
        out = std::move(result);
        if (error)
            error->clear();
        return true;
    }
    catch (const std::exception& e)
    {
        return fail(e.what());
    }
}
} // namespace procedural
