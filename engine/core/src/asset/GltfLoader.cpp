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

#include <algorithm>
#include <cmath>
#include <cstring>

namespace vipterra {

namespace {

const tinygltf::Accessor* TryGetAccessor(const tinygltf::Model& model, int index) noexcept {
    if (index < 0 || index >= static_cast<int>(model.accessors.size())) return nullptr;
    return &model.accessors[static_cast<std::size_t>(index)];
}

// 读取 glTF 访问器中的标量/向量字节为指针，并执行完整边界与步幅校验防越界读
const std::uint8_t* GetAccessorDataPtr(const tinygltf::Model& model, const tinygltf::Accessor& accessor, std::size_t& outStride) {
    outStride = 0;
    if (accessor.count == 0) return nullptr;
    if (accessor.bufferView < 0 || accessor.bufferView >= static_cast<int>(model.bufferViews.size())) {
        return nullptr;
    }
    const auto& view = model.bufferViews[static_cast<std::size_t>(accessor.bufferView)];
    if (view.buffer < 0 || view.buffer >= static_cast<int>(model.buffers.size())) {
        return nullptr;
    }
    const auto& buffer = model.buffers[static_cast<std::size_t>(view.buffer)];
    const int compSize = tinygltf::GetComponentSizeInBytes(static_cast<std::uint32_t>(accessor.componentType));
    const int numComps = tinygltf::GetNumComponentsInType(static_cast<std::uint32_t>(accessor.type));
    if (compSize <= 0 || numComps <= 0) return nullptr;
    const std::size_t elemSize = static_cast<std::size_t>(compSize) * static_cast<std::size_t>(numComps);
    const int byteStride = accessor.ByteStride(view);
    if (byteStride < 0) return nullptr;
    const std::size_t stride = (byteStride > 0) ? static_cast<std::size_t>(byteStride) : elemSize;
    if (stride < elemSize) return nullptr;

    const std::size_t bufSize = buffer.data.size();
    const std::size_t viewOffset = static_cast<std::size_t>(view.byteOffset);
    const std::size_t accOffset = static_cast<std::size_t>(accessor.byteOffset);
    if (viewOffset > bufSize || accOffset > bufSize - viewOffset) return nullptr;
    const std::size_t offset = viewOffset + accOffset;
    const std::size_t avail = bufSize - offset;
    if (elemSize > avail) return nullptr;
    if (accessor.count - 1u > (avail - elemSize) / stride) return nullptr;

    outStride = stride;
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
        if (img.bits == 16 && img.pixel_type == TINYGLTF_COMPONENT_TYPE_UNSIGNED_SHORT) {
            if (img.image.size() < pixelCount * static_cast<std::size_t>(comp) * 2u) {
                return {};
            }
            auto read16 = [&](std::size_t byteOff) noexcept -> std::uint8_t {
                std::uint16_t v = 0;
                std::memcpy(&v, img.image.data() + byteOff, 2);
                return static_cast<std::uint8_t>(v >> 8);
            };
            for (std::size_t i = 0; i < pixelCount; ++i) {
                const std::size_t srcBase = i * static_cast<std::size_t>(comp) * 2u;
                const std::size_t dstBase = i * 4u;
                data.pixels[dstBase + 0] = read16(srcBase + 0);
                data.pixels[dstBase + 1] = comp >= 2 ? read16(srcBase + 2) : data.pixels[dstBase + 0];
                data.pixels[dstBase + 2] = comp >= 3 ? read16(srcBase + 4) : data.pixels[dstBase + 0];
                data.pixels[dstBase + 3] = comp >= 4 ? read16(srcBase + 6) : 255;
            }
        } else {
            if (img.image.size() < pixelCount * static_cast<std::size_t>(comp)) {
                return {};
            }
            for (std::size_t i = 0; i < pixelCount; ++i) {
                const std::size_t srcBase = i * static_cast<std::size_t>(comp);
                const std::size_t dstBase = i * 4u;
                data.pixels[dstBase + 0] = img.image[srcBase + 0];
                data.pixels[dstBase + 1] = comp >= 2 ? img.image[srcBase + 1] : img.image[srcBase + 0];
                data.pixels[dstBase + 2] = comp >= 3 ? img.image[srcBase + 2] : img.image[srcBase + 0];
                data.pixels[dstBase + 3] = comp >= 4 ? img.image[srcBase + 3] : 255;
            }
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

    const auto* posAccPtr = TryGetAccessor(model, posIt->second);
    if (!posAccPtr || posAccPtr->type != TINYGLTF_TYPE_VEC3 || posAccPtr->componentType != TINYGLTF_COMPONENT_TYPE_FLOAT) {
        return false;
    }
    const auto& posAcc = *posAccPtr;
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
        if (const auto* nrmAcc = TryGetAccessor(model, nrmIt->second);
            nrmAcc && nrmAcc->type == TINYGLTF_TYPE_VEC3 && nrmAcc->componentType == TINYGLTF_COMPONENT_TYPE_FLOAT) {
            std::size_t nrmStride = 0;
            const std::uint8_t* nrmPtr = GetAccessorDataPtr(model, *nrmAcc, nrmStride);
            if (nrmPtr && nrmAcc->count == posAcc.count) {
                for (std::size_t i = 0; i < posAcc.count; ++i) {
                    float xyz[3]{};
                    std::memcpy(xyz, nrmPtr + i * nrmStride, sizeof(xyz));
                    const Vec3 n(xyz[0], xyz[1], xyz[2]);
                    const float len2 = glm::dot(n, n);
                    outMesh.vertices[i].normal = (len2 > 1e-8f) ? (n / std::sqrt(len2)) : Vec3(0.0f, 1.0f, 0.0f);
                }
            }
        }
    }

    if (auto uvIt = prim.attributes.find("TEXCOORD_0"); uvIt != prim.attributes.end()) {
        if (const auto* uvAcc = TryGetAccessor(model, uvIt->second);
            uvAcc && uvAcc->type == TINYGLTF_TYPE_VEC2 && uvAcc->componentType == TINYGLTF_COMPONENT_TYPE_FLOAT) {
            std::size_t uvStride = 0;
            const std::uint8_t* uvPtr = GetAccessorDataPtr(model, *uvAcc, uvStride);
            if (uvPtr && uvAcc->count == posAcc.count) {
                for (std::size_t i = 0; i < posAcc.count; ++i) {
                    float uv[2]{};
                    std::memcpy(uv, uvPtr + i * uvStride, sizeof(uv));
                    outMesh.vertices[i].texCoord = Vec2(uv[0], uv[1]);
                }
            }
        }
    }

    bool hasTangents = false;
    if (auto tanIt = prim.attributes.find("TANGENT"); tanIt != prim.attributes.end()) {
        if (const auto* tanAcc = TryGetAccessor(model, tanIt->second);
            tanAcc && tanAcc->type == TINYGLTF_TYPE_VEC4 && tanAcc->componentType == TINYGLTF_COMPONENT_TYPE_FLOAT) {
            std::size_t tanStride = 0;
            const std::uint8_t* tanPtr = GetAccessorDataPtr(model, *tanAcc, tanStride);
            if (tanPtr && tanAcc->count == posAcc.count) {
                hasTangents = true;
                for (std::size_t i = 0; i < posAcc.count; ++i) {
                    float xyzw[4]{};
                    std::memcpy(xyzw, tanPtr + i * tanStride, sizeof(xyzw));
                    outMesh.vertices[i].tangent = Vec4(xyzw[0], xyzw[1], xyzw[2], xyzw[3]);
                }
            }
        }
    }

    // 解析蒙皮骨骼索引（JOINTS_0）与权重（WEIGHTS_0）；先读权重以便越界骨骼索引清零而非强行归并到最后一根骨骼
    std::vector<Vec4> parsedWeights(posAcc.count, Vec4(0.0f));
    bool hasWeights = false;
    if (auto wIt = prim.attributes.find("WEIGHTS_0"); wIt != prim.attributes.end()) {
        if (const auto* wAcc = TryGetAccessor(model, wIt->second); wAcc && wAcc->type == TINYGLTF_TYPE_VEC4) {
            std::size_t wStride = 0;
            const std::uint8_t* wPtr = GetAccessorDataPtr(model, *wAcc, wStride);
            if (wPtr && wAcc->count == posAcc.count) {
                hasWeights = true;
                for (std::size_t i = 0; i < posAcc.count; ++i) {
                    const std::uint8_t* p = wPtr + i * wStride;
                    Vec4 w(0.0f);
                    if (wAcc->componentType == TINYGLTF_COMPONENT_TYPE_FLOAT) {
                        std::memcpy(&w.x, p, sizeof(float) * 4);
                    } else if (wAcc->componentType == TINYGLTF_COMPONENT_TYPE_UNSIGNED_BYTE) {
                        w = Vec4(p[0], p[1], p[2], p[3]) / 255.0f;
                    } else if (wAcc->componentType == TINYGLTF_COMPONENT_TYPE_UNSIGNED_SHORT) {
                        std::uint16_t v[4]{}; std::memcpy(v, p, sizeof(v));
                        w = Vec4(v[0], v[1], v[2], v[3]) / 65535.0f;
                    }
                    parsedWeights[i] = w;
                }
            }
        }
    }
    if (auto jIt = prim.attributes.find("JOINTS_0"); jIt != prim.attributes.end()) {
        if (const auto* jAcc = TryGetAccessor(model, jIt->second); jAcc && jAcc->type == TINYGLTF_TYPE_VEC4) {
            std::size_t jStride = 0;
            const std::uint8_t* jPtr = GetAccessorDataPtr(model, *jAcc, jStride);
            if (jPtr && jAcc->count == posAcc.count) {
                for (std::size_t i = 0; i < posAcc.count; ++i) {
                    const std::uint8_t* p = jPtr + i * jStride;
                    UVec4 j(0u);
                    if (jAcc->componentType == TINYGLTF_COMPONENT_TYPE_UNSIGNED_BYTE) {
                        j = UVec4(p[0], p[1], p[2], p[3]);
                    } else if (jAcc->componentType == TINYGLTF_COMPONENT_TYPE_UNSIGNED_SHORT) {
                        std::uint16_t v[4]{}; std::memcpy(v, p, sizeof(v));
                        j = UVec4(v[0], v[1], v[2], v[3]);
                    } else if (jAcc->componentType == TINYGLTF_COMPONENT_TYPE_UNSIGNED_INT) {
                        std::uint32_t v[4]{}; std::memcpy(v, p, sizeof(v));
                        j = UVec4(v[0], v[1], v[2], v[3]);
                    }
                    for (int c = 0; c < 4; ++c) {
                        if (j[c] >= kMaxBones) {
                            j[c] = 0u;
                            parsedWeights[i][c] = 0.0f;
                        }
                    }
                    outMesh.vertices[i].joints = j;
                }
            }
        }
    }
    if (hasWeights) {
        for (std::size_t i = 0; i < posAcc.count; ++i) {
            const Vec4 w = parsedWeights[i];
            const float sum = w.x + w.y + w.z + w.w;
            outMesh.vertices[i].weights = (sum > 1e-5f) ? (w / sum) : Vec4(0.0f);
        }
    }

    // 解析可选顶点颜色（COLOR_0，支持 VEC3/VEC4 及 float/u8/u16）
    if (auto cIt = prim.attributes.find("COLOR_0"); cIt != prim.attributes.end()) {
        if (const auto* cAcc = TryGetAccessor(model, cIt->second);
            cAcc && (cAcc->type == TINYGLTF_TYPE_VEC3 || cAcc->type == TINYGLTF_TYPE_VEC4)) {
            std::size_t cStride = 0;
            const std::uint8_t* cPtr = GetAccessorDataPtr(model, *cAcc, cStride);
            const int compCount = (cAcc->type == TINYGLTF_TYPE_VEC3) ? 3 : 4;
            if (cPtr && cAcc->count == posAcc.count) {
                for (std::size_t i = 0; i < posAcc.count; ++i) {
                    const std::uint8_t* p = cPtr + i * cStride;
                    Vec4 col(1.0f);
                    if (cAcc->componentType == TINYGLTF_COMPONENT_TYPE_FLOAT) {
                        float v[4]{1.0f, 1.0f, 1.0f, 1.0f};
                        std::memcpy(v, p, sizeof(float) * static_cast<std::size_t>(compCount));
                        col = Vec4(v[0], v[1], v[2], v[3]);
                    } else if (cAcc->componentType == TINYGLTF_COMPONENT_TYPE_UNSIGNED_BYTE) {
                        col.r = static_cast<float>(p[0]) / 255.0f;
                        col.g = static_cast<float>(p[1]) / 255.0f;
                        col.b = static_cast<float>(p[2]) / 255.0f;
                        col.a = (compCount == 4) ? (static_cast<float>(p[3]) / 255.0f) : 1.0f;
                    } else if (cAcc->componentType == TINYGLTF_COMPONENT_TYPE_UNSIGNED_SHORT) {
                        std::uint16_t v[4]{65535, 65535, 65535, 65535};
                        std::memcpy(v, p, sizeof(std::uint16_t) * static_cast<std::size_t>(compCount));
                        col = Vec4(v[0], v[1], v[2], v[3]) / 65535.0f;
                    }
                    outMesh.vertices[i].color = col;
                }
            }
        }
    }

    // 解析变形目标（Morph Targets）
    for (std::size_t ti = 0; ti < prim.targets.size(); ++ti) {
        const auto& targetMap = prim.targets[ti];
        MorphTargetDelta mt;
        mt.name = "Target_" + std::to_string(ti);
        if (auto pIt = targetMap.find("POSITION"); pIt != targetMap.end()) {
            if (const auto* acc = TryGetAccessor(model, pIt->second);
                acc && acc->type == TINYGLTF_TYPE_VEC3 && acc->componentType == TINYGLTF_COMPONENT_TYPE_FLOAT) {
                std::size_t stride = 0;
                const std::uint8_t* ptr = GetAccessorDataPtr(model, *acc, stride);
                if (ptr && acc->count == posAcc.count) {
                    mt.positionDeltas.resize(acc->count);
                    for (std::size_t i = 0; i < acc->count; ++i) {
                        float xyz[3]{}; std::memcpy(xyz, ptr + i * stride, sizeof(xyz));
                        mt.positionDeltas[i] = Vec3(xyz[0], xyz[1], xyz[2]);
                    }
                }
            }
        }
        if (auto nIt = targetMap.find("NORMAL"); nIt != targetMap.end()) {
            if (const auto* acc = TryGetAccessor(model, nIt->second);
                acc && acc->type == TINYGLTF_TYPE_VEC3 && acc->componentType == TINYGLTF_COMPONENT_TYPE_FLOAT) {
                std::size_t stride = 0;
                const std::uint8_t* ptr = GetAccessorDataPtr(model, *acc, stride);
                if (ptr && acc->count == posAcc.count) {
                    mt.normalDeltas.resize(acc->count);
                    for (std::size_t i = 0; i < acc->count; ++i) {
                        float xyz[3]{}; std::memcpy(xyz, ptr + i * stride, sizeof(xyz));
                        mt.normalDeltas[i] = Vec3(xyz[0], xyz[1], xyz[2]);
                    }
                }
            }
        }
        outMesh.morphTargets.push_back(std::move(mt));
    }

    if (prim.indices >= 0) {
        if (const auto* idxAcc = TryGetAccessor(model, prim.indices); idxAcc && idxAcc->type == TINYGLTF_TYPE_SCALAR) {
            std::size_t idxStride = 0;
            const std::uint8_t* idxPtr = GetAccessorDataPtr(model, *idxAcc, idxStride);
            if (idxPtr && idxAcc->count > 0) {
                outMesh.indices.resize(idxAcc->count);
                for (std::size_t i = 0; i < idxAcc->count; ++i) {
                    const std::uint8_t* p = idxPtr + i * idxStride;
                    if (idxAcc->componentType == TINYGLTF_COMPONENT_TYPE_UNSIGNED_INT) {
                        std::uint32_t v = 0; std::memcpy(&v, p, 4);
                        outMesh.indices[i] = v;
                    } else if (idxAcc->componentType == TINYGLTF_COMPONENT_TYPE_UNSIGNED_SHORT) {
                        std::uint16_t v = 0; std::memcpy(&v, p, 2);
                        outMesh.indices[i] = static_cast<std::uint32_t>(v);
                    } else if (idxAcc->componentType == TINYGLTF_COMPONENT_TYPE_UNSIGNED_BYTE) {
                        outMesh.indices[i] = static_cast<std::uint32_t>(*p);
                    }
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
        const std::string msg = "glTF file not found: " + resolved;
        if (outError) *outError = msg;
        VIPTERRA_LOG_ERROR("GltfLoader", msg);
        return false;
    }

    tinygltf::TinyGLTF loader;
    tinygltf::FsCallbacks fsCb{};
    fsCb.FileExists = [](const std::string& absFilename, void*) -> bool {
        return FileSystem::Exists(absFilename);
    };
    fsCb.ExpandFilePath = [](const std::string& filePath, void*) -> std::string {
        return fs::u8path(filePath).lexically_normal().u8string();
    };
    fsCb.ReadWholeFile = [](std::vector<unsigned char>* out, std::string* errOut, const std::string& absFilename, void*) -> bool {
        if (!out) return false;
        if (!FileSystem::ReadBinaryFile(absFilename, *out)) {
            if (errOut) *errOut = "Failed to read file via FileSystem: " + absFilename;
            return false;
        }
        return true;
    };
    fsCb.WriteWholeFile = [](std::string* errOut, const std::string& absFilename, const std::vector<unsigned char>& contents, void*) -> bool {
        if (!FileSystem::WriteBinaryFile(absFilename, contents.data(), contents.size())) {
            if (errOut) *errOut = "Failed to write file via FileSystem: " + absFilename;
            return false;
        }
        return true;
    };
    fsCb.GetFileSizeInBytes = [](size_t* filesizeOut, std::string* errOut, const std::string& absFilename, void*) -> bool {
        std::error_code ec;
        const auto sz = fs::file_size(fs::u8path(absFilename), ec);
        if (ec) {
            if (errOut) *errOut = ec.message();
            return false;
        }
        if (filesizeOut) *filesizeOut = static_cast<size_t>(sz);
        return true;
    };
    loader.SetFsCallbacks(fsCb);

    tinygltf::Model model;
    std::string err, warn;

    const std::string lower = fs::u8path(resolved).extension().u8string();
    const bool isBinary = (lower == ".glb" || lower == ".GLB");

    const bool ok = isBinary
        ? loader.LoadBinaryFromFile(&model, &err, &warn, resolved)
        : loader.LoadASCIIFromFile(&model, &err, &warn, resolved);

    if (!warn.empty()) {
        VIPTERRA_LOG_WARN("GltfLoader", "Load warning (", resolved, "): ", warn);
    }
    if (!ok) {
        if (outError) *outError = err;
        VIPTERRA_LOG_ERROR("GltfLoader", "Failed to parse glTF (", resolved, "): ", err);
        return false;
    }

    outAsset = GltfAsset{};
    // 优先使用相对于当前项目根目录的可移植路径，保证 .vscene 跨机器复用
    const std::string normResolved = FileSystem::NormalizePath(resolved);
    std::string portablePath = FileSystem::NormalizePath(path);
    const std::string projRoot = FileSystem::GetProjectRoot();
    if (!projRoot.empty() && normResolved.rfind(projRoot + "/", 0) == 0) {
        portablePath = normResolved.substr(projRoot.size() + 1);
    } else if (const std::size_t assetsPos = normResolved.rfind("/assets/"); assetsPos != std::string::npos) {
        portablePath = normResolved.substr(assetsPos + 1);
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

        if (srcNode.matrix.size() == 16) {
            Mat4 m(1.0f);
            for (int col = 0; col < 4; ++col) {
                for (int row = 0; row < 4; ++row) {
                    m[col][row] = static_cast<float>(srcNode.matrix[static_cast<std::size_t>(col * 4 + row)]);
                }
            }
            dst.position = Vec3(m[3]);
            Vec3 c0(m[0]), c1(m[1]), c2(m[2]);
            float sx = glm::length(c0);
            float sy = glm::length(c1);
            float sz = glm::length(c2);
            if (sx > 1e-6f) c0 /= sx; else c0 = Vec3(1.0f, 0.0f, 0.0f);
            if (sy > 1e-6f) c1 /= sy; else c1 = Vec3(0.0f, 1.0f, 0.0f);
            if (sz > 1e-6f) c2 /= sz; else c2 = Vec3(0.0f, 0.0f, 1.0f);
            Mat3 rotMat(c0, c1, c2);
            if (glm::determinant(rotMat) < 0.0f) {
                sx = -sx;
                rotMat[0] = -rotMat[0];
            }
            dst.scale = Vec3(sx, sy, sz);
            dst.rotation = glm::normalize(glm::quat_cast(rotMat));
        } else {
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
        }
        if (srcNode.mesh >= 0 && srcNode.mesh < static_cast<int>(meshToPrims.size())) {
            dst.primitiveIndices = meshToPrims[srcNode.mesh];
        }
        dst.skinIndex = srcNode.skin;
        outAsset.nodes[ni] = std::move(dst);
    }

    for (std::size_t ni = 0; ni < model.nodes.size(); ++ni) {
        for (int childIdx : model.nodes[ni].children) {
            if (childIdx >= 0 && childIdx < static_cast<int>(outAsset.nodes.size())) {
                outAsset.nodes[childIdx].parentIndex = static_cast<int>(ni);
            }
        }
    }

    // 3. 解析骨骼蒙皮（Skins）
    std::unordered_map<int, int> nodeToBoneIdx;
    for (std::size_t si = 0; si < model.skins.size(); ++si) {
        const auto& srcSkin = model.skins[si];
        Skeleton skel;
        skel.name = srcSkin.name.empty() ? ("Skeleton_" + std::to_string(si)) : srcSkin.name;

        std::vector<Mat4> invBindMats(srcSkin.joints.size(), Mat4(1.0f));
        if (const auto* ibmAcc = TryGetAccessor(model, srcSkin.inverseBindMatrices);
            ibmAcc && ibmAcc->type == TINYGLTF_TYPE_MAT4 && ibmAcc->componentType == TINYGLTF_COMPONENT_TYPE_FLOAT) {
            std::size_t stride = 0;
            const std::uint8_t* ptr = GetAccessorDataPtr(model, *ibmAcc, stride);
            if (ptr) {
                const std::size_t copyCount = std::min<std::size_t>(invBindMats.size(), ibmAcc->count);
                for (std::size_t bi = 0; bi < copyCount; ++bi) {
                    std::memcpy(&invBindMats[bi][0][0], ptr + bi * stride, sizeof(float) * 16);
                }
            }
        }

        std::unordered_map<int, int> localNodeToBone;
        for (std::size_t bi = 0; bi < srcSkin.joints.size(); ++bi) {
            localNodeToBone[srcSkin.joints[bi]] = static_cast<int>(bi);
            nodeToBoneIdx[srcSkin.joints[bi]] = static_cast<int>(bi);
        }

        skel.bones.resize(srcSkin.joints.size());
        for (std::size_t bi = 0; bi < srcSkin.joints.size(); ++bi) {
            const int nodeIdx = srcSkin.joints[bi];
            BoneInfo& bone = skel.bones[bi];
            bone.nodeIndex = nodeIdx;
            bone.inverseBindMatrix = invBindMats[bi];
            if (nodeIdx >= 0 && nodeIdx < static_cast<int>(outAsset.nodes.size())) {
                const auto& nd = outAsset.nodes[nodeIdx];
                bone.name = nd.name;
                bone.bindPosition = nd.position;
                bone.bindRotation = nd.rotation;
                bone.bindScale = nd.scale;
                if (auto it = localNodeToBone.find(nd.parentIndex); it != localNodeToBone.end()) {
                    bone.parentIndex = it->second;
                }
            } else {
                bone.name = "Bone_" + std::to_string(bi);
            }
        }
        skel.Finalize();
        outAsset.skeletons.push_back(std::move(skel));
    }

    // 4. 解析关键帧动画剪辑（Animations）
    for (std::size_t ai = 0; ai < model.animations.size(); ++ai) {
        const auto& srcAnim = model.animations[ai];
        AnimationClip clip;
        clip.name = srcAnim.name.empty() ? ("Anim_" + std::to_string(ai)) : srcAnim.name;

        for (const auto& srcCh : srcAnim.channels) {
            if (srcCh.sampler < 0 || srcCh.sampler >= static_cast<int>(srcAnim.samplers.size())) continue;
            const auto& sampler = srcAnim.samplers[srcCh.sampler];
            if (sampler.input < 0 || sampler.output < 0) continue;

            AnimChannel ch;
            ch.nodeIndex = srcCh.target_node;
            if (auto bIt = nodeToBoneIdx.find(ch.nodeIndex); bIt != nodeToBoneIdx.end()) {
                ch.boneIndex = bIt->second;
            }
            if (srcCh.target_path == "translation") ch.property = AnimTargetProperty::Translation;
            else if (srcCh.target_path == "rotation") ch.property = AnimTargetProperty::Rotation;
            else if (srcCh.target_path == "scale") ch.property = AnimTargetProperty::Scale;
            else if (srcCh.target_path == "weights") ch.property = AnimTargetProperty::Weights;
            else continue;

            if (sampler.interpolation == "STEP") ch.interpolation = AnimInterpolation::Step;
            else if (sampler.interpolation == "CUBICSPLINE") ch.interpolation = AnimInterpolation::CubicSpline;
            else ch.interpolation = AnimInterpolation::Linear;

            const auto* tAcc = TryGetAccessor(model, sampler.input);
            if (!tAcc || tAcc->type != TINYGLTF_TYPE_SCALAR || tAcc->componentType != TINYGLTF_COMPONENT_TYPE_FLOAT) continue;
            std::size_t tStride = 0;
            const std::uint8_t* tPtr = GetAccessorDataPtr(model, *tAcc, tStride);
            if (!tPtr || tAcc->count == 0) continue;
            ch.times.resize(tAcc->count);
            for (std::size_t ti = 0; ti < tAcc->count; ++ti) {
                std::memcpy(&ch.times[ti], tPtr + ti * tStride, sizeof(float));
                clip.duration = std::max(clip.duration, ch.times[ti]);
            }

            const auto* vAcc = TryGetAccessor(model, sampler.output);
            if (!vAcc) continue;
            std::size_t vStride = 0;
            const std::uint8_t* vPtr = GetAccessorDataPtr(model, *vAcc, vStride);
            const int numComps = tinygltf::GetNumComponentsInType(static_cast<std::uint32_t>(vAcc->type));
            if (!vPtr || vAcc->count == 0 || numComps <= 0) continue;
            ch.values.resize(vAcc->count * static_cast<std::size_t>(numComps));
            for (std::size_t vi = 0; vi < vAcc->count; ++vi) {
                const std::uint8_t* p = vPtr + vi * vStride;
                for (int c = 0; c < numComps; ++c) {
                    const std::size_t dstIdx = vi * static_cast<std::size_t>(numComps) + static_cast<std::size_t>(c);
                    if (vAcc->componentType == TINYGLTF_COMPONENT_TYPE_FLOAT) {
                        std::memcpy(&ch.values[dstIdx], p + c * sizeof(float), sizeof(float));
                    } else if (vAcc->componentType == TINYGLTF_COMPONENT_TYPE_UNSIGNED_BYTE) {
                        ch.values[dstIdx] = static_cast<float>(p[c]) / 255.0f;
                    } else if (vAcc->componentType == TINYGLTF_COMPONENT_TYPE_UNSIGNED_SHORT) {
                        std::uint16_t sv = 0; std::memcpy(&sv, p + c * 2, 2);
                        ch.values[dstIdx] = static_cast<float>(sv) / 65535.0f;
                    } else if (vAcc->componentType == TINYGLTF_COMPONENT_TYPE_BYTE) {
                        const std::int8_t sv = static_cast<std::int8_t>(p[c]);
                        ch.values[dstIdx] = std::max(static_cast<float>(sv) / 127.0f, -1.0f);
                    } else if (vAcc->componentType == TINYGLTF_COMPONENT_TYPE_SHORT) {
                        std::int16_t sv = 0; std::memcpy(&sv, p + c * 2, 2);
                        ch.values[dstIdx] = std::max(static_cast<float>(sv) / 32767.0f, -1.0f);
                    }
                }
            }
            clip.channels.push_back(std::move(ch));
        }
        outAsset.animations.push_back(std::move(clip));
    }
    outAsset.BuildClipIndex();

    VIPTERRA_LOG_INFO("GltfLoader", "Loaded glTF: ", outAsset.sourcePath,
                      " (Primitives=", outAsset.primitives.size(),
                      ", Nodes=", outAsset.nodes.size(),
                      ", Skins=", outAsset.skeletons.size(),
                      ", Anims=", outAsset.animations.size(),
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

        if (node.skinIndex >= 0 && !asset.skeletons.empty()) {
            auto& anim = world.AddComponent<AnimatorComponent>(e);
            anim.assetPath = asset.sourcePath;
            anim.skeletonIndex = node.skinIndex;
            if (!asset.animations.empty()) {
                anim.currentClip = asset.animations.front().name;
            }
        }

        if (node.primitiveIndices.size() == 1) {
            const auto& prim = asset.primitives[node.primitiveIndices[0]];
            auto& mr = world.AddComponent<MeshRendererComponent>(e);
            mr.meshPath = prim.key;
            mr.material = prim.material;
        } else if (node.primitiveIndices.size() > 1) {
            Uuid animUuid{};
            if (const auto* eTag = world.GetComponent<TagComponent>(e)) {
                animUuid = eTag->uuid;
            }
            for (std::uint32_t pIdx : node.primitiveIndices) {
                const auto& prim = asset.primitives[pIdx];
                Entity sub = world.CreateEntity(node.name + "_Prim" + std::to_string(pIdx));
                world.SetParent(sub, e);
                auto& mr = world.AddComponent<MeshRendererComponent>(sub);
                mr.meshPath = prim.key;
                mr.material = prim.material;
                if (node.skinIndex >= 0 && !asset.skeletons.empty()) {
                    auto& link = world.AddComponent<SkeletonLinkComponent>(sub);
                    link.animatorEntity = e;
                    link.animatorUuid = animUuid;
                }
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

bool GltfLoader::WriteProceduralSkinnedGlb(const std::string& outputPath) {
    tinygltf::Model model;
    model.asset.version = "2.0";
    model.asset.generator = "VIPTERRA SkinnedGen";

    // 生成 3 段竖直堆叠关节柱（Root y=0 -> Torso y=0.6 -> Arm y=1.2）
    MeshData meshData = ProceduralMesh::CreateCylinder(0.28f, 1.8f, 16);
    for (auto& v : meshData.vertices) {
        v.position.y += 0.9f; // 原点置于脚底 y=0
    }
    meshData.RecomputeBounds();

    std::vector<Vec3> positions, normals, morphPosDelta;
    std::vector<Vec2> uvs;
    std::vector<Vec4> tangents, weights;
    std::vector<std::uint16_t> joints;
    for (const auto& v : meshData.vertices) {
        positions.push_back(v.position);
        normals.push_back(v.normal);
        uvs.push_back(v.texCoord);
        tangents.push_back(v.tangent);
        morphPosDelta.push_back(Vec3(0.0f, v.position.y * 0.25f, 0.0f));

        const float h = v.position.y;
        Vec4 w(0.0f);
        std::uint16_t j[4]{0, 1, 2, 0};
        if (h < 0.6f) {
            const float t = std::clamp(h / 0.6f, 0.0f, 1.0f);
            w = Vec4(1.0f - t * 0.5f, t * 0.5f, 0.0f, 0.0f);
        } else if (h < 1.2f) {
            const float t = std::clamp((h - 0.6f) / 0.6f, 0.0f, 1.0f);
            w = Vec4(0.0f, 1.0f - t * 0.6f, t * 0.6f, 0.0f);
        } else {
            w = Vec4(0.0f, 0.2f, 0.8f, 0.0f);
        }
        weights.push_back(w);
        joints.insert(joints.end(), j, j + 4);
    }

    // 3 根骨骼的逆绑定矩阵：各自相对模型空间位移 (0,0,0)、(0,0.6,0)、(0,1.2,0)
    const Mat4 ibm[3] = {
        glm::translate(Mat4(1.0f), Vec3(0.0f,  0.0f, 0.0f)),
        glm::translate(Mat4(1.0f), Vec3(0.0f, -0.6f, 0.0f)),
        glm::translate(Mat4(1.0f), Vec3(0.0f, -1.2f, 0.0f))
    };

    const float idleTimes[3] = { 0.0f, 0.4f, 0.8f };
    const Quat iq0 = glm::quat(glm::radians(Vec3(0.0f, 0.0f, 0.0f)));
    const Quat iq1 = glm::quat(glm::radians(Vec3(0.0f, 0.0f, 18.0f)));
    const float idleRots[12] = { iq0.x, iq0.y, iq0.z, iq0.w, iq1.x, iq1.y, iq1.z, iq1.w, iq0.x, iq0.y, iq0.z, iq0.w };

    const float actTimes[3] = { 0.0f, 0.3f, 0.6f };
    const Quat aq1 = glm::quat(glm::radians(Vec3(0.0f, 0.0f, 75.0f)));
    const float actRots[12] = { iq0.x, iq0.y, iq0.z, iq0.w, aq1.x, aq1.y, aq1.z, aq1.w, iq0.x, iq0.y, iq0.z, iq0.w };

    tinygltf::Buffer bin;
    auto append = [&](const void* data, std::size_t bytes, int target) -> int {
        while (bin.data.size() % 4 != 0) bin.data.push_back(0);
        const std::size_t off = bin.data.size();
        const auto* ptr = static_cast<const std::uint8_t*>(data);
        bin.data.insert(bin.data.end(), ptr, ptr + bytes);
        tinygltf::BufferView bv;
        bv.buffer = 0; bv.byteOffset = off; bv.byteLength = bytes; bv.target = target;
        const int idx = static_cast<int>(model.bufferViews.size());
        model.bufferViews.push_back(bv);
        return idx;
    };

    const int bvPos   = append(positions.data(), positions.size() * sizeof(Vec3), TINYGLTF_TARGET_ARRAY_BUFFER);
    const int bvNrm   = append(normals.data(), normals.size() * sizeof(Vec3), TINYGLTF_TARGET_ARRAY_BUFFER);
    const int bvUv    = append(uvs.data(), uvs.size() * sizeof(Vec2), TINYGLTF_TARGET_ARRAY_BUFFER);
    const int bvTan   = append(tangents.data(), tangents.size() * sizeof(Vec4), TINYGLTF_TARGET_ARRAY_BUFFER);
    const int bvJnt   = append(joints.data(), joints.size() * sizeof(std::uint16_t), TINYGLTF_TARGET_ARRAY_BUFFER);
    const int bvWgt   = append(weights.data(), weights.size() * sizeof(Vec4), TINYGLTF_TARGET_ARRAY_BUFFER);
    const int bvMorph = append(morphPosDelta.data(), morphPosDelta.size() * sizeof(Vec3), TINYGLTF_TARGET_ARRAY_BUFFER);
    const int bvIdx   = append(meshData.indices.data(), meshData.indices.size() * sizeof(std::uint32_t), TINYGLTF_TARGET_ELEMENT_ARRAY_BUFFER);
    const int bvIbm   = append(ibm, sizeof(ibm), 0);
    const int bvIdleT = append(idleTimes, sizeof(idleTimes), 0);
    const int bvIdleR = append(idleRots, sizeof(idleRots), 0);
    const int bvActT  = append(actTimes, sizeof(actTimes), 0);
    const int bvActR  = append(actRots, sizeof(actRots), 0);
    model.buffers.push_back(std::move(bin));

    auto makeAcc = [&](int bv, int compType, std::size_t count, int type) -> int {
        tinygltf::Accessor acc;
        acc.bufferView = bv; acc.componentType = compType; acc.count = count; acc.type = type;
        const int idx = static_cast<int>(model.accessors.size());
        model.accessors.push_back(acc);
        return idx;
    };

    const int accPos   = makeAcc(bvPos,   TINYGLTF_COMPONENT_TYPE_FLOAT, positions.size(), TINYGLTF_TYPE_VEC3);
    model.accessors[accPos].minValues = { meshData.bounds.min.x, meshData.bounds.min.y, meshData.bounds.min.z };
    model.accessors[accPos].maxValues = { meshData.bounds.max.x, meshData.bounds.max.y, meshData.bounds.max.z };
    const int accNrm   = makeAcc(bvNrm,   TINYGLTF_COMPONENT_TYPE_FLOAT, normals.size(), TINYGLTF_TYPE_VEC3);
    const int accUv    = makeAcc(bvUv,    TINYGLTF_COMPONENT_TYPE_FLOAT, uvs.size(), TINYGLTF_TYPE_VEC2);
    const int accTan   = makeAcc(bvTan,   TINYGLTF_COMPONENT_TYPE_FLOAT, tangents.size(), TINYGLTF_TYPE_VEC4);
    const int accJnt   = makeAcc(bvJnt,   TINYGLTF_COMPONENT_TYPE_UNSIGNED_SHORT, positions.size(), TINYGLTF_TYPE_VEC4);
    const int accWgt   = makeAcc(bvWgt,   TINYGLTF_COMPONENT_TYPE_FLOAT, weights.size(), TINYGLTF_TYPE_VEC4);
    const int accMorph = makeAcc(bvMorph, TINYGLTF_COMPONENT_TYPE_FLOAT, morphPosDelta.size(), TINYGLTF_TYPE_VEC3);
    const int accIdx   = makeAcc(bvIdx,   TINYGLTF_COMPONENT_TYPE_UNSIGNED_INT, meshData.indices.size(), TINYGLTF_TYPE_SCALAR);
    const int accIbm   = makeAcc(bvIbm,   TINYGLTF_COMPONENT_TYPE_FLOAT, 3, TINYGLTF_TYPE_MAT4);
    const int accIdleT = makeAcc(bvIdleT, TINYGLTF_COMPONENT_TYPE_FLOAT, 3, TINYGLTF_TYPE_SCALAR);
    model.accessors[accIdleT].minValues = { 0.0 }; model.accessors[accIdleT].maxValues = { 0.8 };
    const int accIdleR = makeAcc(bvIdleR, TINYGLTF_COMPONENT_TYPE_FLOAT, 3, TINYGLTF_TYPE_VEC4);
    const int accActT  = makeAcc(bvActT,  TINYGLTF_COMPONENT_TYPE_FLOAT, 3, TINYGLTF_TYPE_SCALAR);
    model.accessors[accActT].minValues = { 0.0 }; model.accessors[accActT].maxValues = { 0.6 };
    const int accActR  = makeAcc(bvActR,  TINYGLTF_COMPONENT_TYPE_FLOAT, 3, TINYGLTF_TYPE_VEC4);

    tinygltf::Material mat;
    mat.name = "SkinnedArmor";
    mat.pbrMetallicRoughness.baseColorFactor = { 0.35, 0.72, 0.88, 1.0 };
    mat.pbrMetallicRoughness.metallicFactor = 0.25;
    mat.pbrMetallicRoughness.roughnessFactor = 0.35;
    model.materials.push_back(mat);

    tinygltf::Primitive prim;
    prim.attributes["POSITION"]   = accPos;
    prim.attributes["NORMAL"]     = accNrm;
    prim.attributes["TEXCOORD_0"] = accUv;
    prim.attributes["TANGENT"]    = accTan;
    prim.attributes["JOINTS_0"]   = accJnt;
    prim.attributes["WEIGHTS_0"]  = accWgt;
    prim.targets.push_back({ {"POSITION", accMorph} });
    prim.indices = accIdx;
    prim.material = 0;
    prim.mode = TINYGLTF_MODE_TRIANGLES;

    tinygltf::Mesh gltfMesh;
    gltfMesh.name = "SkinnedRig";
    gltfMesh.primitives.push_back(prim);
    model.meshes.push_back(gltfMesh);

    // 节点 0=MeshNode (绑定 Skin 0), 1=Root, 2=Torso, 3=Arm
    tinygltf::Node meshNode, nRoot, nTorso, nArm;
    meshNode.name = "SkinnedRig"; meshNode.mesh = 0; meshNode.skin = 0;
    nRoot.name = "Root"; nRoot.translation = {0.0, 0.0, 0.0}; nRoot.children = {2};
    nTorso.name = "Torso"; nTorso.translation = {0.0, 0.6, 0.0}; nTorso.children = {3};
    nArm.name = "Arm"; nArm.translation = {0.0, 0.6, 0.0};
    model.nodes = { meshNode, nRoot, nTorso, nArm };

    tinygltf::Skin skin;
    skin.name = "CharacterSkeleton";
    skin.joints = { 1, 2, 3 };
    skin.skeleton = 1;
    skin.inverseBindMatrices = accIbm;
    model.skins.push_back(skin);

    auto makeAnim = [&](const std::string& name, int targetNode, int accT, int accR) {
        tinygltf::Animation anim;
        anim.name = name;
        tinygltf::AnimationSampler smp;
        smp.input = accT; smp.output = accR; smp.interpolation = "LINEAR";
        anim.samplers.push_back(smp);
        tinygltf::AnimationChannel ch;
        ch.sampler = 0; ch.target_node = targetNode; ch.target_path = "rotation";
        anim.channels.push_back(ch);
        model.animations.push_back(anim);
    };
    makeAnim("Idle", 2, accIdleT, accIdleR);
    makeAnim("Action", 3, accActT, accActR);

    tinygltf::Scene scene;
    scene.name = "SkinnedScene";
    scene.nodes = { 0, 1 };
    model.scenes.push_back(scene);
    model.defaultScene = 0;

    FileSystem::EnsureDirectory(fs::u8path(outputPath).parent_path().u8string());
    tinygltf::TinyGLTF writer;
    return writer.WriteGltfSceneToFile(&model, outputPath, true, true, false, true);
}

bool GltfLoader::WriteProceduralMultiPrimSkinnedGlb(const std::string& outputPath) {
    tinygltf::Model model;
    model.asset.version = "2.0";
    model.asset.generator = "VIPTERRA MultiPrimSkinnedGen";

    // 下半段与上半段分别拆分为 2 个不同材质 Primitive，挂在同一蒙皮节点下
    MeshData lowerMesh = ProceduralMesh::CreateCylinder(0.28f, 0.9f, 16);
    for (auto& v : lowerMesh.vertices) v.position.y += 0.45f;
    lowerMesh.RecomputeBounds();

    MeshData upperMesh = ProceduralMesh::CreateCylinder(0.24f, 0.9f, 16);
    for (auto& v : upperMesh.vertices) v.position.y += 1.35f;
    upperMesh.RecomputeBounds();

    tinygltf::Buffer bin;
    auto append = [&](const void* data, std::size_t bytes, int target) -> int {
        while (bin.data.size() % 4 != 0) bin.data.push_back(0);
        const std::size_t off = bin.data.size();
        const auto* ptr = static_cast<const std::uint8_t*>(data);
        bin.data.insert(bin.data.end(), ptr, ptr + bytes);
        tinygltf::BufferView bv;
        bv.buffer = 0; bv.byteOffset = off; bv.byteLength = bytes; bv.target = target;
        const int idx = static_cast<int>(model.bufferViews.size());
        model.bufferViews.push_back(bv);
        return idx;
    };
    auto makeAcc = [&](int bv, int compType, std::size_t count, int type) -> int {
        tinygltf::Accessor acc;
        acc.bufferView = bv; acc.componentType = compType; acc.count = count; acc.type = type;
        const int idx = static_cast<int>(model.accessors.size());
        model.accessors.push_back(acc);
        return idx;
    };

    auto buildPrim = [&](const MeshData& md, int matIdx) -> tinygltf::Primitive {
        std::vector<Vec3> pos, nrm, morphD;
        std::vector<Vec2> uv;
        std::vector<Vec4> tan, wgt;
        std::vector<std::uint16_t> jnt;
        pos.reserve(md.vertices.size());
        nrm.reserve(md.vertices.size());
        uv.reserve(md.vertices.size());
        tan.reserve(md.vertices.size());
        wgt.reserve(md.vertices.size());
        morphD.reserve(md.vertices.size());
        jnt.reserve(md.vertices.size() * 4);
        for (const auto& v : md.vertices) {
            pos.push_back(v.position);
            nrm.push_back(v.normal);
            uv.push_back(v.texCoord);
            tan.push_back(v.tangent);
            morphD.push_back(Vec3(0.0f, v.position.y * 0.2f, 0.0f));
            const float h = v.position.y;
            if (h < 0.6f) {
                wgt.emplace_back(0.6f, 0.4f, 0.0f, 0.0f);
            } else if (h < 1.2f) {
                wgt.emplace_back(0.0f, 0.5f, 0.5f, 0.0f);
            } else {
                wgt.emplace_back(0.0f, 0.15f, 0.85f, 0.0f);
            }
            jnt.push_back(0); jnt.push_back(1); jnt.push_back(2); jnt.push_back(0);
        }

        const int bvP = append(pos.data(), pos.size() * sizeof(Vec3), TINYGLTF_TARGET_ARRAY_BUFFER);
        const int bvN = append(nrm.data(), nrm.size() * sizeof(Vec3), TINYGLTF_TARGET_ARRAY_BUFFER);
        const int bvU = append(uv.data(), uv.size() * sizeof(Vec2), TINYGLTF_TARGET_ARRAY_BUFFER);
        const int bvT = append(tan.data(), tan.size() * sizeof(Vec4), TINYGLTF_TARGET_ARRAY_BUFFER);
        const int bvJ = append(jnt.data(), jnt.size() * sizeof(std::uint16_t), TINYGLTF_TARGET_ARRAY_BUFFER);
        const int bvW = append(wgt.data(), wgt.size() * sizeof(Vec4), TINYGLTF_TARGET_ARRAY_BUFFER);
        const int bvM = append(morphD.data(), morphD.size() * sizeof(Vec3), TINYGLTF_TARGET_ARRAY_BUFFER);
        const int bvI = append(md.indices.data(), md.indices.size() * sizeof(std::uint32_t), TINYGLTF_TARGET_ELEMENT_ARRAY_BUFFER);

        const int aP = makeAcc(bvP, TINYGLTF_COMPONENT_TYPE_FLOAT, pos.size(), TINYGLTF_TYPE_VEC3);
        model.accessors[aP].minValues = { md.bounds.min.x, md.bounds.min.y, md.bounds.min.z };
        model.accessors[aP].maxValues = { md.bounds.max.x, md.bounds.max.y, md.bounds.max.z };
        const int aN = makeAcc(bvN, TINYGLTF_COMPONENT_TYPE_FLOAT, nrm.size(), TINYGLTF_TYPE_VEC3);
        const int aU = makeAcc(bvU, TINYGLTF_COMPONENT_TYPE_FLOAT, uv.size(), TINYGLTF_TYPE_VEC2);
        const int aT = makeAcc(bvT, TINYGLTF_COMPONENT_TYPE_FLOAT, tan.size(), TINYGLTF_TYPE_VEC4);
        const int aJ = makeAcc(bvJ, TINYGLTF_COMPONENT_TYPE_UNSIGNED_SHORT, pos.size(), TINYGLTF_TYPE_VEC4);
        const int aW = makeAcc(bvW, TINYGLTF_COMPONENT_TYPE_FLOAT, wgt.size(), TINYGLTF_TYPE_VEC4);
        const int aM = makeAcc(bvM, TINYGLTF_COMPONENT_TYPE_FLOAT, morphD.size(), TINYGLTF_TYPE_VEC3);
        const int aI = makeAcc(bvI, TINYGLTF_COMPONENT_TYPE_UNSIGNED_INT, md.indices.size(), TINYGLTF_TYPE_SCALAR);

        tinygltf::Primitive prim;
        prim.attributes["POSITION"] = aP;
        prim.attributes["NORMAL"] = aN;
        prim.attributes["TEXCOORD_0"] = aU;
        prim.attributes["TANGENT"] = aT;
        prim.attributes["JOINTS_0"] = aJ;
        prim.attributes["WEIGHTS_0"] = aW;
        prim.targets.push_back({ {"POSITION", aM} });
        prim.indices = aI;
        prim.material = matIdx;
        prim.mode = TINYGLTF_MODE_TRIANGLES;
        return prim;
    };

    tinygltf::Material matLower, matUpper;
    matLower.name = "LowerArmor";
    matLower.pbrMetallicRoughness.baseColorFactor = { 0.85, 0.35, 0.25, 1.0 };
    matLower.pbrMetallicRoughness.roughnessFactor = 0.45;
    matUpper.name = "UpperArmor";
    matUpper.pbrMetallicRoughness.baseColorFactor = { 0.25, 0.78, 0.92, 1.0 };
    matUpper.pbrMetallicRoughness.roughnessFactor = 0.30;
    model.materials = { matLower, matUpper };

    tinygltf::Mesh gltfMesh;
    gltfMesh.name = "MultiPrimSkinnedRig";
    gltfMesh.primitives.push_back(buildPrim(lowerMesh, 0));
    gltfMesh.primitives.push_back(buildPrim(upperMesh, 1));
    model.meshes.push_back(std::move(gltfMesh));

    const Mat4 ibm[3] = {
        glm::translate(Mat4(1.0f), Vec3(0.0f,  0.0f, 0.0f)),
        glm::translate(Mat4(1.0f), Vec3(0.0f, -0.6f, 0.0f)),
        glm::translate(Mat4(1.0f), Vec3(0.0f, -1.2f, 0.0f))
    };
    const float times[3] = { 0.0f, 0.3f, 0.6f };
    const Quat q0 = glm::quat(glm::radians(Vec3(0.0f, 0.0f, 0.0f)));
    const Quat q1 = glm::quat(glm::radians(Vec3(0.0f, 0.0f, 70.0f)));
    const float rots[12] = { q0.x, q0.y, q0.z, q0.w, q1.x, q1.y, q1.z, q1.w, q0.x, q0.y, q0.z, q0.w };

    const int bvIbm = append(ibm, sizeof(ibm), 0);
    const int bvT = append(times, sizeof(times), 0);
    const int bvR = append(rots, sizeof(rots), 0);
    const int aIbm = makeAcc(bvIbm, TINYGLTF_COMPONENT_TYPE_FLOAT, 3, TINYGLTF_TYPE_MAT4);
    const int aT = makeAcc(bvT, TINYGLTF_COMPONENT_TYPE_FLOAT, 3, TINYGLTF_TYPE_SCALAR);
    model.accessors[aT].minValues = { 0.0 };
    model.accessors[aT].maxValues = { 0.6 };
    const int aR = makeAcc(bvR, TINYGLTF_COMPONENT_TYPE_FLOAT, 3, TINYGLTF_TYPE_VEC4);
    model.buffers.push_back(std::move(bin));

    tinygltf::Node meshNode, nRoot, nTorso, nArm;
    meshNode.name = "MultiPrimSkinnedRig";
    meshNode.mesh = 0;
    meshNode.skin = 0;
    meshNode.scale = { 1.2, 1.2, 1.2 };
    nRoot.name = "Root"; nRoot.translation = {0.0, 0.0, 0.0}; nRoot.children = {2};
    nTorso.name = "Torso"; nTorso.translation = {0.0, 0.6, 0.0}; nTorso.children = {3};
    nArm.name = "Arm"; nArm.translation = {0.0, 0.6, 0.0};
    model.nodes = { meshNode, nRoot, nTorso, nArm };

    tinygltf::Skin skin;
    skin.name = "MultiPrimSkeleton";
    skin.joints = { 1, 2, 3 };
    skin.skeleton = 1;
    skin.inverseBindMatrices = aIbm;
    model.skins.push_back(skin);

    tinygltf::Animation anim;
    anim.name = "Action";
    tinygltf::AnimationSampler smp;
    smp.input = aT; smp.output = aR; smp.interpolation = "LINEAR";
    anim.samplers.push_back(smp);
    tinygltf::AnimationChannel ch;
    ch.sampler = 0; ch.target_node = 3; ch.target_path = "rotation";
    anim.channels.push_back(ch);
    model.animations.push_back(anim);

    tinygltf::Scene scene;
    scene.name = "MultiPrimScene";
    scene.nodes = { 0, 1 };
    model.scenes.push_back(scene);
    model.defaultScene = 0;

    FileSystem::EnsureDirectory(fs::u8path(outputPath).parent_path().u8string());
    tinygltf::TinyGLTF writer;
    return writer.WriteGltfSceneToFile(&model, outputPath, true, true, false, true);
}

} // namespace vipterra
