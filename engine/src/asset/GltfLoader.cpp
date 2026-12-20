/**
 * @file GltfLoader.cpp
 * @brief glTF 2.0 / GLB 完整导入、ECS 实例化与标准 PBR 测试模型写出实现
 */

#include "vipterra/asset/GltfLoader.h"
#include "vipterra/asset/ProceduralMesh.h"
#include "vipterra/core/FileSystem.h"
#include "vipterra/core/Log.h"

#if defined(_MSC_VER)
#pragma warning(push, 0)
#endif
// 注意：实现宏已在 StbImpl.cpp 中定义，此处仅包含声明
#include <tiny_gltf.h>
#include <stb_image_write.h>
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

#include <cmath>
#include <cstring>

namespace vipterra {

namespace {

// 读取 glTF 访问器中的标量/向量字节为 float 数组指针偏移辅助
const std::uint8_t* GetAccessorDataPtr(const tinygltf::Model& model, const tinygltf::Accessor& accessor, std::size_t& outStride) {
    if (accessor.bufferView < 0 || accessor.bufferView >= static_cast<int>(model.bufferViews.size())) {
        outStride = 0;
        return nullptr;
    }
    const auto& view = model.bufferViews[accessor.bufferView];
    if (view.buffer < 0 || view.buffer >= static_cast<int>(model.buffers.size())) {
        outStride = 0;
        return nullptr;
    }
    const auto& buffer = model.buffers[view.buffer];
    const int byteStride = accessor.ByteStride(view);
    outStride = byteStride > 0 ? static_cast<std::size_t>(byteStride) : 0;
    const std::size_t offset = static_cast<std::size_t>(view.byteOffset) + static_cast<std::size_t>(accessor.byteOffset);
    if (offset >= buffer.data.size()) return nullptr;
    return buffer.data.data() + offset;
}

std::string MakeEmbeddedTexKey(const std::string& gltfPath, int textureIndex) {
    return "gltf_tex://" + FileSystem::NormalizePath(gltfPath) + "#" + std::to_string(textureIndex);
}

std::string ExtractTextureKey(
    const tinygltf::Model& model,
    const std::string& gltfPath,
    int textureIndex,
    bool srgb,
    std::unordered_map<std::string, ImageDataRGBA8>& outEmbedded
) {
    if (textureIndex < 0 || textureIndex >= static_cast<int>(model.textures.size())) {
        return {};
    }
    const auto& tex = model.textures[textureIndex];
    if (tex.source < 0 || tex.source >= static_cast<int>(model.images.size())) {
        return {};
    }
    const auto& img = model.images[tex.source];
    if (img.width <= 0 || img.height <= 0 || img.image.empty()) {
        return {};
    }

    const std::string key = MakeEmbeddedTexKey(gltfPath, textureIndex);
    if (outEmbedded.find(key) == outEmbedded.end()) {
        ImageDataRGBA8 data;
        data.width = img.width;
        data.height = img.height;
        data.srgb = srgb;
        const std::size_t pixelCount = static_cast<std::size_t>(img.width) * img.height;
        data.pixels.resize(pixelCount * 4, 255);

        const int comp = std::max(1, img.component);
        for (std::size_t i = 0; i < pixelCount; ++i) {
            const std::size_t srcBase = i * static_cast<std::size_t>(comp);
            const std::size_t dstBase = i * 4;
            data.pixels[dstBase + 0] = img.image[srcBase + 0];
            data.pixels[dstBase + 1] = comp >= 2 ? img.image[srcBase + 1] : img.image[srcBase + 0];
            data.pixels[dstBase + 2] = comp >= 3 ? img.image[srcBase + 2] : img.image[srcBase + 0];
            data.pixels[dstBase + 3] = comp >= 4 ? img.image[srcBase + 3] : 255;
        }
        outEmbedded.emplace(key, std::move(data));
    }
    return key;
}

PbrMaterialData ConvertMaterial(
    const tinygltf::Model& model,
    const std::string& gltfPath,
    int materialIndex,
    std::unordered_map<std::string, ImageDataRGBA8>& outEmbedded
) {
    PbrMaterialData mat;
    if (materialIndex < 0 || materialIndex >= static_cast<int>(model.materials.size())) {
        return mat;
    }

    const auto& src = model.materials[materialIndex];
    mat.name = src.name.empty() ? ("Material_" + std::to_string(materialIndex)) : src.name;
    mat.doubleSided = src.doubleSided;
    mat.alphaCutoff = static_cast<float>(src.alphaCutoff);

    if (src.alphaMode == "MASK") {
        mat.alphaMode = AlphaMode::Mask;
    } else if (src.alphaMode == "BLEND") {
        mat.alphaMode = AlphaMode::Blend;
    } else {
        mat.alphaMode = AlphaMode::Opaque;
    }

    const auto& pbr = src.pbrMetallicRoughness;
    if (pbr.baseColorFactor.size() == 4) {
        mat.baseColorFactor = Vec4(
            static_cast<float>(pbr.baseColorFactor[0]),
            static_cast<float>(pbr.baseColorFactor[1]),
            static_cast<float>(pbr.baseColorFactor[2]),
            static_cast<float>(pbr.baseColorFactor[3])
        );
    }
    mat.metallicFactor = static_cast<float>(pbr.metallicFactor);
    mat.roughnessFactor = static_cast<float>(pbr.roughnessFactor);

    if (src.emissiveFactor.size() == 3) {
        mat.emissiveFactor = Vec3(
            static_cast<float>(src.emissiveFactor[0]),
            static_cast<float>(src.emissiveFactor[1]),
            static_cast<float>(src.emissiveFactor[2])
        );
    }

    mat.normalScale = static_cast<float>(src.normalTexture.scale);
    mat.occlusionStrength = static_cast<float>(src.occlusionTexture.strength);

    // 提取全部 5 张标准 PBR 纹理（BaseColor 与 Emissive 为 sRGB 空间，其余为线性空间）
    mat.baseColorTexture = ExtractTextureKey(model, gltfPath, pbr.baseColorTexture.index, true, outEmbedded);
    mat.metallicRoughnessTexture = ExtractTextureKey(model, gltfPath, pbr.metallicRoughnessTexture.index, false, outEmbedded);
    mat.normalTexture = ExtractTextureKey(model, gltfPath, src.normalTexture.index, false, outEmbedded);
    mat.occlusionTexture = ExtractTextureKey(model, gltfPath, src.occlusionTexture.index, false, outEmbedded);
    mat.emissiveTexture = ExtractTextureKey(model, gltfPath, src.emissiveTexture.index, true, outEmbedded);

    return mat;
}

bool ExtractPrimitiveMesh(const tinygltf::Model& model, const tinygltf::Primitive& prim, MeshData& outMesh) {
    auto posIt = prim.attributes.find("POSITION");
    if (posIt == prim.attributes.end()) return false;

    const auto& posAcc = model.accessors[posIt->second];
    std::size_t posStride = 0;
    const std::uint8_t* posPtr = GetAccessorDataPtr(model, posAcc, posStride);
    if (!posPtr || posAcc.count == 0) return false;

    outMesh.vertices.resize(posAcc.count);
    for (std::size_t i = 0; i < posAcc.count; ++i) {
        float xyz[3]{};
        std::memcpy(xyz, posPtr + i * posStride, sizeof(xyz));
        outMesh.vertices[i].position = Vec3(xyz[0], xyz[1], xyz[2]);
    }

    if (auto nrmIt = prim.attributes.find("NORMAL"); nrmIt != prim.attributes.end()) {
        const auto& nrmAcc = model.accessors[nrmIt->second];
        std::size_t nrmStride = 0;
        const std::uint8_t* nrmPtr = GetAccessorDataPtr(model, nrmAcc, nrmStride);
        if (nrmPtr && nrmAcc.count == posAcc.count) {
            for (std::size_t i = 0; i < posAcc.count; ++i) {
                float xyz[3]{};
                std::memcpy(xyz, nrmPtr + i * nrmStride, sizeof(xyz));
                outMesh.vertices[i].normal = glm::normalize(Vec3(xyz[0], xyz[1], xyz[2]));
            }
        }
    }

    if (auto uvIt = prim.attributes.find("TEXCOORD_0"); uvIt != prim.attributes.end()) {
        const auto& uvAcc = model.accessors[uvIt->second];
        std::size_t uvStride = 0;
        const std::uint8_t* uvPtr = GetAccessorDataPtr(model, uvAcc, uvStride);
        if (uvPtr && uvAcc.count == posAcc.count) {
            for (std::size_t i = 0; i < posAcc.count; ++i) {
                float uv[2]{};
                std::memcpy(uv, uvPtr + i * uvStride, sizeof(uv));
                outMesh.vertices[i].texCoord = Vec2(uv[0], uv[1]);
            }
        }
    }

    bool hasTangents = false;
    if (auto tanIt = prim.attributes.find("TANGENT"); tanIt != prim.attributes.end()) {
        const auto& tanAcc = model.accessors[tanIt->second];
        std::size_t tanStride = 0;
        const std::uint8_t* tanPtr = GetAccessorDataPtr(model, tanAcc, tanStride);
        if (tanPtr && tanAcc.count == posAcc.count) {
            hasTangents = true;
            for (std::size_t i = 0; i < posAcc.count; ++i) {
                float xyzw[4]{};
                std::memcpy(xyzw, tanPtr + i * tanStride, sizeof(xyzw));
                outMesh.vertices[i].tangent = Vec4(xyzw[0], xyzw[1], xyzw[2], xyzw[3]);
            }
        }
    }

    if (prim.indices >= 0) {
        const auto& idxAcc = model.accessors[prim.indices];
        std::size_t idxStride = 0;
        const std::uint8_t* idxPtr = GetAccessorDataPtr(model, idxAcc, idxStride);
        if (idxPtr && idxAcc.count > 0) {
            outMesh.indices.resize(idxAcc.count);
            for (std::size_t i = 0; i < idxAcc.count; ++i) {
                const std::uint8_t* p = idxPtr + i * idxStride;
                if (idxAcc.componentType == TINYGLTF_COMPONENT_TYPE_UNSIGNED_INT) {
                    std::uint32_t v = 0; std::memcpy(&v, p, 4);
                    outMesh.indices[i] = v;
                } else if (idxAcc.componentType == TINYGLTF_COMPONENT_TYPE_UNSIGNED_SHORT) {
                    std::uint16_t v = 0; std::memcpy(&v, p, 2);
                    outMesh.indices[i] = static_cast<std::uint32_t>(v);
                } else if (idxAcc.componentType == TINYGLTF_COMPONENT_TYPE_UNSIGNED_BYTE) {
                    outMesh.indices[i] = static_cast<std::uint32_t>(*p);
                }
            }
        }
    } else {
        outMesh.indices.resize(posAcc.count);
        for (std::size_t i = 0; i < posAcc.count; ++i) {
            outMesh.indices[i] = static_cast<std::uint32_t>(i);
        }
    }

    if (!hasTangents) {
        ProceduralMesh::ComputeTangents(outMesh);
    }
    outMesh.RecomputeBounds();
    return true;
}

std::vector<std::uint8_t> EncodeRgbaPng(int w, int h, const std::vector<std::uint8_t>& rgba) {
    std::vector<std::uint8_t> out;
    auto cb = [](void* ctx, void* data, int size) {
        auto* v = static_cast<std::vector<std::uint8_t>*>(ctx);
        const auto* p = static_cast<const std::uint8_t*>(data);
        v->insert(v->end(), p, p + size);
    };
    stbi_write_png_to_func(cb, &out, w, h, 4, rgba.data(), w * 4);
    return out;
}

} // namespace

bool GltfLoader::LoadFromFile(const std::string& path, GltfAsset& outAsset, std::string* outError) {
    const std::string resolved = FileSystem::ResolveAssetPath(path);
    if (!FileSystem::Exists(resolved)) {
        const std::string msg = "glTF 文件不存在: " + resolved;
        if (outError) *outError = msg;
        VIPTERRA_LOG_ERROR("GltfLoader", msg);
        return false;
    }

    tinygltf::TinyGLTF loader;
    tinygltf::Model model;
    std::string err, warn;

    const std::string lower = fs::u8path(resolved).extension().u8string();
    const bool isBinary = (lower == ".glb" || lower == ".GLB");

    const bool ok = isBinary
        ? loader.LoadBinaryFromFile(&model, &err, &warn, resolved)
        : loader.LoadASCIIFromFile(&model, &err, &warn, resolved);

    if (!warn.empty()) {
        VIPTERRA_LOG_WARN("GltfLoader", "加载警告 (", resolved, "): ", warn);
    }
    if (!ok) {
        if (outError) *outError = err;
        VIPTERRA_LOG_ERROR("GltfLoader", "解析 glTF 失败 (", resolved, "): ", err);
        return false;
    }

    outAsset = GltfAsset{};
    // 优先使用相对于工作目录的可移植路径（包含 assets/ 时截取相对片段），保证 .vscene 跨机器复用
    std::string portablePath = FileSystem::NormalizePath(path);
    const std::size_t assetsPos = FileSystem::NormalizePath(resolved).rfind("/assets/");
    if (assetsPos != std::string::npos) {
        portablePath = FileSystem::NormalizePath(resolved).substr(assetsPos + 1);
    }
    outAsset.sourcePath = portablePath;

    // 1. 提取全部 mesh -> primitive 并记录每个 mesh 对应的 primitiveIndex 列表
    std::vector<std::vector<std::uint32_t>> meshToPrims(model.meshes.size());
    for (std::size_t mi = 0; mi < model.meshes.size(); ++mi) {
        const auto& mesh = model.meshes[mi];
        for (std::size_t pi = 0; pi < mesh.primitives.size(); ++pi) {
            const auto& prim = mesh.primitives[pi];
            GltfMeshPrimitive outPrim;
            if (!ExtractPrimitiveMesh(model, prim, outPrim.mesh)) continue;

            outPrim.key = "gltf_mesh://" + outAsset.sourcePath + "#" + std::to_string(mi) + "_" + std::to_string(pi);
            outPrim.mesh.name = mesh.name.empty() ? ("Mesh_" + std::to_string(mi)) : mesh.name;
            outPrim.material = ConvertMaterial(model, outAsset.sourcePath, prim.material, outAsset.embeddedTextures);

            outAsset.totalBounds.Expand(outPrim.mesh.bounds);
            const std::uint32_t globalIdx = static_cast<std::uint32_t>(outAsset.primitives.size());
            outAsset.primitives.push_back(std::move(outPrim));
            meshToPrims[mi].push_back(globalIdx);
        }
    }

    // 2. 提取节点层级与局部 TRS 变换
    outAsset.nodes.resize(model.nodes.size());
    for (std::size_t ni = 0; ni < model.nodes.size(); ++ni) {
        const auto& srcNode = model.nodes[ni];
        GltfNode dst;
        dst.name = srcNode.name.empty() ? ("Node_" + std::to_string(ni)) : srcNode.name;

        if (srcNode.translation.size() == 3) {
            dst.position = Vec3(static_cast<float>(srcNode.translation[0]),
                                static_cast<float>(srcNode.translation[1]),
                                static_cast<float>(srcNode.translation[2]));
        }
        if (srcNode.rotation.size() == 4) {
            // glTF 四元数顺序为 (x, y, z, w)，GLM 构造顺序为 (w, x, y, z)
            dst.rotation = Quat(static_cast<float>(srcNode.rotation[3]),
                                static_cast<float>(srcNode.rotation[0]),
                                static_cast<float>(srcNode.rotation[1]),
                                static_cast<float>(srcNode.rotation[2]));
        }
        if (srcNode.scale.size() == 3) {
            dst.scale = Vec3(static_cast<float>(srcNode.scale[0]),
                             static_cast<float>(srcNode.scale[1]),
                             static_cast<float>(srcNode.scale[2]));
        }
        if (srcNode.mesh >= 0 && srcNode.mesh < static_cast<int>(meshToPrims.size())) {
            dst.primitiveIndices = meshToPrims[srcNode.mesh];
        }
        outAsset.nodes[ni] = std::move(dst);
    }

    for (std::size_t ni = 0; ni < model.nodes.size(); ++ni) {
        for (int childIdx : model.nodes[ni].children) {
            if (childIdx >= 0 && childIdx < static_cast<int>(outAsset.nodes.size())) {
                outAsset.nodes[childIdx].parentIndex = static_cast<int>(ni);
            }
        }
    }

    VIPTERRA_LOG_INFO("GltfLoader", "成功加载 glTF: ", outAsset.sourcePath,
                      " (Primitives=", outAsset.primitives.size(),
                      ", Nodes=", outAsset.nodes.size(),
                      ", Textures=", outAsset.embeddedTextures.size(), ")");
    return true;
}

Entity GltfLoader::InstantiateIntoWorld(World& world, const GltfAsset& asset, const std::string& rootNameOverride) {
    const std::string rootName = rootNameOverride.empty()
        ? fs::u8path(asset.sourcePath).stem().u8string()
        : rootNameOverride;

    Entity root = world.CreateEntity(rootName.empty() ? "GltfModel" : rootName);
    std::vector<Entity> nodeEntities(asset.nodes.size(), Entity::Null());

    for (std::size_t i = 0; i < asset.nodes.size(); ++i) {
        const auto& node = asset.nodes[i];
        Entity e = world.CreateEntity(node.name);
        auto* tf = world.GetComponent<TransformComponent>(e);
        tf->position = node.position;
        tf->rotation = node.rotation;
        tf->scale = node.scale;
        tf->dirty = true;
        nodeEntities[i] = e;

        if (node.primitiveIndices.size() == 1) {
            const auto& prim = asset.primitives[node.primitiveIndices[0]];
            auto& mr = world.AddComponent<MeshRendererComponent>(e);
            mr.meshPath = prim.key;
            mr.material = prim.material;
        } else if (node.primitiveIndices.size() > 1) {
            for (std::uint32_t pIdx : node.primitiveIndices) {
                const auto& prim = asset.primitives[pIdx];
                Entity sub = world.CreateEntity(node.name + "_Prim" + std::to_string(pIdx));
                world.SetParent(sub, e);
                auto& mr = world.AddComponent<MeshRendererComponent>(sub);
                mr.meshPath = prim.key;
                mr.material = prim.material;
            }
        }
    }

    for (std::size_t i = 0; i < asset.nodes.size(); ++i) {
        const int pIdx = asset.nodes[i].parentIndex;
        if (pIdx >= 0 && pIdx < static_cast<int>(nodeEntities.size())) {
            world.SetParent(nodeEntities[i], nodeEntities[pIdx]);
        } else {
            world.SetParent(nodeEntities[i], root);
        }
    }

    return root;
}

bool GltfLoader::WriteProceduralShowcaseGlb(const std::string& outputPath, bool asCrateVariant) {
    tinygltf::Model model;
    model.asset.version = "2.0";
    model.asset.generator = "VIPTERRA AssetGen";

    // 生成几何体
    MeshData meshData = asCrateVariant
        ? ProceduralMesh::CreateCube(1.0f)
        : ProceduralMesh::CreateSphere(0.75f, 48, 24);

    // 生成 256x256 程序化 PBR 贴图（BaseColor / Normal / MetallicRoughness / Emissive）
    constexpr int kTexSize = 256;
    std::vector<std::uint8_t> baseColor(kTexSize * kTexSize * 4);
    std::vector<std::uint8_t> normalMap(kTexSize * kTexSize * 4);
    std::vector<std::uint8_t> mrMap(kTexSize * kTexSize * 4);
    std::vector<std::uint8_t> emissiveMap(kTexSize * kTexSize * 4);

    for (int y = 0; y < kTexSize; ++y) {
        for (int x = 0; x < kTexSize; ++x) {
            const float u = static_cast<float>(x) / kTexSize;
            const float v = static_cast<float>(y) / kTexSize;
            const std::size_t idx = (static_cast<std::size_t>(y) * kTexSize + x) * 4;

            if (asCrateVariant) {
                // 工业金属箱：边框高金属度 + 中部暗灰涂装 + 斜向微凸起法线 + 角落警示灯发光
                const bool border = (u < 0.1f || u > 0.9f || v < 0.1f || v > 0.9f);
                const bool diag = std::fabs((u - v)) < 0.045f || std::fabs((u + v - 1.0f)) < 0.045f;
                const bool light = (u > 0.44f && u < 0.56f && v > 0.44f && v < 0.56f);

                if (border || diag) {
                    baseColor[idx + 0] = 175; baseColor[idx + 1] = 128; baseColor[idx + 2] = 68; baseColor[idx + 3] = 255;
                    mrMap[idx + 0] = 255; mrMap[idx + 1] = 90; mrMap[idx + 2] = 230; mrMap[idx + 3] = 255; // 高金属低粗糙
                    normalMap[idx + 0] = 128; normalMap[idx + 1] = 128; normalMap[idx + 2] = 255; normalMap[idx + 3] = 255;
                } else {
                    const std::uint8_t panel = static_cast<std::uint8_t>(55 + 15 * std::sin(u * 40.0f));
                    baseColor[idx + 0] = panel; baseColor[idx + 1] = panel + 8; baseColor[idx + 2] = panel + 18; baseColor[idx + 3] = 255;
                    mrMap[idx + 0] = 220; mrMap[idx + 1] = 175; mrMap[idx + 2] = 40; mrMap[idx + 3] = 255;
                    const std::uint8_t nx = static_cast<std::uint8_t>(128 + 20 * std::cos(u * 32.0f));
                    normalMap[idx + 0] = nx; normalMap[idx + 1] = 128; normalMap[idx + 2] = 248; normalMap[idx + 3] = 255;
                }
                if (light) {
                    emissiveMap[idx + 0] = 40; emissiveMap[idx + 1] = 190; emissiveMap[idx + 2] = 255; emissiveMap[idx + 3] = 255;
                } else {
                    emissiveMap[idx + 0] = 0; emissiveMap[idx + 1] = 0; emissiveMap[idx + 2] = 0; emissiveMap[idx + 3] = 255;
                }
            } else {
                // PBR 演示球：蓝金格纹 + 拉丝法线 + 变化金属/粗糙度带 + 细腻发光环
                const float wave = std::sin(u * 16.0f * 3.1415926f) * std::cos(v * 8.0f * 3.1415926f);
                const bool goldBand = (std::fabs(v - 0.5f) < 0.08f) || (std::fabs(v - 0.25f) < 0.025f) || (std::fabs(v - 0.75f) < 0.025f);
                const bool glowRing = (std::fabs(v - 0.5f) < 0.015f);

                if (goldBand) {
                    baseColor[idx + 0] = 232; baseColor[idx + 1] = 186; baseColor[idx + 2] = 88; baseColor[idx + 3] = 255;
                    mrMap[idx + 0] = 255; mrMap[idx + 1] = 46; mrMap[idx + 2] = 250; mrMap[idx + 3] = 255; // G=粗糙度 B=金属度
                } else {
                    baseColor[idx + 0] = static_cast<std::uint8_t>(45 + 30 * (wave * 0.5f + 0.5f));
                    baseColor[idx + 1] = static_cast<std::uint8_t>(110 + 45 * (wave * 0.5f + 0.5f));
                    baseColor[idx + 2] = static_cast<std::uint8_t>(195 + 40 * (wave * 0.5f + 0.5f));
                    baseColor[idx + 3] = 255;
                    mrMap[idx + 0] = 240;
                    mrMap[idx + 1] = static_cast<std::uint8_t>(55 + 110 * u);
                    mrMap[idx + 2] = static_cast<std::uint8_t>(180);
                    mrMap[idx + 3] = 255;
                }
                const float dx = std::cos(u * 16.0f * 3.1415926f) * 0.25f;
                const float dy = std::sin(v * 8.0f * 3.1415926f) * 0.25f;
                const Vec3 n = glm::normalize(Vec3(dx, dy, 1.0f));
                normalMap[idx + 0] = static_cast<std::uint8_t>((n.x * 0.5f + 0.5f) * 255.0f);
                normalMap[idx + 1] = static_cast<std::uint8_t>((n.y * 0.5f + 0.5f) * 255.0f);
                normalMap[idx + 2] = static_cast<std::uint8_t>((n.z * 0.5f + 0.5f) * 255.0f);
                normalMap[idx + 3] = 255;

                if (glowRing) {
                    emissiveMap[idx + 0] = 255; emissiveMap[idx + 1] = 175; emissiveMap[idx + 2] = 60; emissiveMap[idx + 3] = 255;
                } else {
                    emissiveMap[idx + 0] = 0; emissiveMap[idx + 1] = 0; emissiveMap[idx + 2] = 0; emissiveMap[idx + 3] = 255;
                }
            }
        }
    }

    // 打包单一二进制 Buffer
    tinygltf::Buffer binBuffer;
    auto appendToBuffer = [&](const void* src, std::size_t sizeBytes, int target) -> int {
        while (binBuffer.data.size() % 4 != 0) binBuffer.data.push_back(0);
        const std::size_t offset = binBuffer.data.size();
        const auto* ptr = static_cast<const std::uint8_t*>(src);
        binBuffer.data.insert(binBuffer.data.end(), ptr, ptr + sizeBytes);
        tinygltf::BufferView bv;
        bv.buffer = 0;
        bv.byteOffset = offset;
        bv.byteLength = sizeBytes;
        bv.target = target;
        const int bvIdx = static_cast<int>(model.bufferViews.size());
        model.bufferViews.push_back(bv);
        return bvIdx;
    };

    std::vector<Vec3> positions, normals;
    std::vector<Vec2> uvs;
    std::vector<Vec4> tangents;
    positions.reserve(meshData.vertices.size());
    normals.reserve(meshData.vertices.size());
    uvs.reserve(meshData.vertices.size());
    tangents.reserve(meshData.vertices.size());
    for (const auto& v : meshData.vertices) {
        positions.push_back(v.position);
        normals.push_back(v.normal);
        uvs.push_back(v.texCoord);
        tangents.push_back(v.tangent);
    }

    const int bvPos = appendToBuffer(positions.data(), positions.size() * sizeof(Vec3), TINYGLTF_TARGET_ARRAY_BUFFER);
    const int bvNrm = appendToBuffer(normals.data(), normals.size() * sizeof(Vec3), TINYGLTF_TARGET_ARRAY_BUFFER);
    const int bvUv  = appendToBuffer(uvs.data(), uvs.size() * sizeof(Vec2), TINYGLTF_TARGET_ARRAY_BUFFER);
    const int bvTan = appendToBuffer(tangents.data(), tangents.size() * sizeof(Vec4), TINYGLTF_TARGET_ARRAY_BUFFER);
    const int bvIdx = appendToBuffer(meshData.indices.data(), meshData.indices.size() * sizeof(std::uint32_t), TINYGLTF_TARGET_ELEMENT_ARRAY_BUFFER);

    auto addPngTexture = [&](const std::vector<std::uint8_t>& rgba, const std::string& name) -> int {
        const auto pngBytes = EncodeRgbaPng(kTexSize, kTexSize, rgba);
        const int bvImg = appendToBuffer(pngBytes.data(), pngBytes.size(), 0);
        tinygltf::Image img;
        img.name = name;
        img.mimeType = "image/png";
        img.bufferView = bvImg;
        const int imgIdx = static_cast<int>(model.images.size());
        model.images.push_back(img);

        tinygltf::Texture tex;
        tex.source = imgIdx;
        tex.sampler = 0;
        const int texIdx = static_cast<int>(model.textures.size());
        model.textures.push_back(tex);
        return texIdx;
    };

    tinygltf::Sampler sampler;
    sampler.magFilter = TINYGLTF_TEXTURE_FILTER_LINEAR;
    sampler.minFilter = TINYGLTF_TEXTURE_FILTER_LINEAR_MIPMAP_LINEAR;
    sampler.wrapS = TINYGLTF_TEXTURE_WRAP_REPEAT;
    sampler.wrapT = TINYGLTF_TEXTURE_WRAP_REPEAT;
    model.samplers.push_back(sampler);

    const int tBase = addPngTexture(baseColor, "BaseColor");
    const int tNrm  = addPngTexture(normalMap, "Normal");
    const int tMr   = addPngTexture(mrMap, "MetallicRoughness");
    const int tEmis = addPngTexture(emissiveMap, "Emissive");

    model.buffers.push_back(std::move(binBuffer));

    auto makeAccessor = [&](int bv, int compType, std::size_t count, int type) -> int {
        tinygltf::Accessor acc;
        acc.bufferView = bv;
        acc.componentType = compType;
        acc.count = count;
        acc.type = type;
        const int idx = static_cast<int>(model.accessors.size());
        model.accessors.push_back(acc);
        return idx;
    };

    const int accPos = makeAccessor(bvPos, TINYGLTF_COMPONENT_TYPE_FLOAT, positions.size(), TINYGLTF_TYPE_VEC3);
    model.accessors[accPos].minValues = { meshData.bounds.min.x, meshData.bounds.min.y, meshData.bounds.min.z };
    model.accessors[accPos].maxValues = { meshData.bounds.max.x, meshData.bounds.max.y, meshData.bounds.max.z };
    const int accNrm = makeAccessor(bvNrm, TINYGLTF_COMPONENT_TYPE_FLOAT, normals.size(), TINYGLTF_TYPE_VEC3);
    const int accUv  = makeAccessor(bvUv,  TINYGLTF_COMPONENT_TYPE_FLOAT, uvs.size(), TINYGLTF_TYPE_VEC2);
    const int accTan = makeAccessor(bvTan, TINYGLTF_COMPONENT_TYPE_FLOAT, tangents.size(), TINYGLTF_TYPE_VEC4);
    const int accIdx = makeAccessor(bvIdx, TINYGLTF_COMPONENT_TYPE_UNSIGNED_INT, meshData.indices.size(), TINYGLTF_TYPE_SCALAR);

    tinygltf::Material mat;
    mat.name = asCrateVariant ? "CratePBR" : "ShowcaseOrbPBR";
    mat.pbrMetallicRoughness.baseColorTexture.index = tBase;
    mat.pbrMetallicRoughness.metallicRoughnessTexture.index = tMr;
    mat.pbrMetallicRoughness.metallicFactor = 1.0;
    mat.pbrMetallicRoughness.roughnessFactor = 1.0;
    mat.normalTexture.index = tNrm;
    mat.normalTexture.scale = 1.0;
    mat.emissiveTexture.index = tEmis;
    mat.emissiveFactor = {1.0, 1.0, 1.0};
    model.materials.push_back(mat);

    tinygltf::Primitive prim;
    prim.attributes["POSITION"] = accPos;
    prim.attributes["NORMAL"] = accNrm;
    prim.attributes["TEXCOORD_0"] = accUv;
    prim.attributes["TANGENT"] = accTan;
    prim.indices = accIdx;
    prim.material = 0;
    prim.mode = TINYGLTF_MODE_TRIANGLES;

    tinygltf::Mesh mesh;
    mesh.name = asCrateVariant ? "IndustrialCrate" : "ShowcaseOrb";
    mesh.primitives.push_back(prim);
    model.meshes.push_back(mesh);

    tinygltf::Node node;
    node.name = mesh.name;
    node.mesh = 0;
    model.nodes.push_back(node);

    tinygltf::Scene scene;
    scene.name = "DefaultScene";
    scene.nodes.push_back(0);
    model.scenes.push_back(scene);
    model.defaultScene = 0;

    FileSystem::EnsureDirectory(fs::u8path(outputPath).parent_path().u8string());
    tinygltf::TinyGLTF writer;
    return writer.WriteGltfSceneToFile(&model, outputPath, true, true, false, true);
}

} // namespace vipterra
