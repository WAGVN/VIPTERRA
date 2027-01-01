/**
 * @file vipterra_cook.cpp
 * @brief VIPTERRA 离线资产烘焙与区域状态检查 CLI 工具（仅链接 vipterra_core，零 ImGui/编辑器依赖）
 */

#include "vipterra/asset/AssetManager.h"
#include "vipterra/asset/AssetPipeline.h"
#include "vipterra/asset/HdriLoader.h"
#include "vipterra/core/FileSystem.h"
#include "vipterra/core/Log.h"
#include "vipterra/core/RegionPersistence.h"

#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

using namespace vipterra;

namespace {

int RunCook(const std::vector<std::string>& args) {
    Logger::Instance().SetMinLevel(LogLevel::Warn);
    const int argc = static_cast<int>(args.size());

    if (argc < 2) {
        std::cout << "Usage:\n"
                  << "  vipterra_cook cook-tex <in.png> <out.vtex> [--format bc1|bc5|bc7] [--linear]\n"
                  << "  vipterra_cook cook-mesh <in.glb> <out.vmesh>\n"
                  << "  vipterra_cook verify <asset.vtex|asset.vmesh>\n"
                  << "  vipterra_cook inspect-region <file.vreg>\n"
                  << "  vipterra_cook migrate-region <file.vreg> <targetVer>\n";
        return 1;
    }

    const std::string& cmd = args[1];
    if (cmd == "cook-tex" && argc >= 4) {
        const std::string& inPath = args[2];
        const std::string& outPath = args[3];
        std::string fmtStr = "bc7";
        bool srgb = true;
        for (int i = 4; i < argc; ++i) {
            const std::string& a = args[i];
            if (a == "--format" && i + 1 < argc) fmtStr = args[++i];
            else if (a == "--linear") srgb = false;
            else if (a == "--srgb") srgb = true;
            else {
                std::cerr << "Unknown option: " << a << "\n";
                return 1;
            }
        }
        VtexFormat fmt = srgb ? VtexFormat::BC7_UNORM_SRGB : VtexFormat::BC7_UNORM;
        if (fmtStr == "bc1") fmt = srgb ? VtexFormat::BC1_UNORM_SRGB : VtexFormat::BC1_UNORM;
        else if (fmtStr == "bc5") fmt = VtexFormat::BC5_UNORM;
        else if (fmtStr != "bc7") {
            std::cerr << "Unsupported texture format: " << fmtStr << " (expected bc1|bc5|bc7)\n";
            return 1;
        }

        ImageDataRGBA8 img;
        if (!ImageIO::LoadImageRGBA8(inPath, img, srgb)) {
            std::cerr << "Failed to load image: " << inPath << "\n";
            return 2;
        }
        if (!CookTextureToVtex(img, fmt, outPath, true)) {
            std::cerr << "Failed to cook texture: " << outPath << "\n";
            return 3;
        }
        std::cout << "Cooked " << outPath << " (" << img.width << "x" << img.height << ")\n";
        return 0;
    }

    if (cmd == "cook-mesh" && argc >= 4) {
        const std::string& inPath = args[2];
        const std::string& outPath = args[3];
        AssetManager assets;
        std::string err;
        auto gltf = assets.LoadGltf(inPath, &err);
        if (!gltf || gltf->primitives.empty()) {
            std::cerr << "Failed to load glTF: " << err << "\n";
            return 2;
        }
        if (gltf->primitives.size() > 1) {
            std::cerr << "Warning: glTF contains " << gltf->primitives.size()
                      << " primitives; cooking primitive[0] only.\n";
        }
        if (!CookMeshToVmesh(gltf->primitives[0].mesh, outPath)) {
            std::cerr << "Failed to cook mesh: " << outPath << "\n";
            return 3;
        }
        std::cout << "Cooked " << outPath << " (3 QEM LODs)\n";
        return 0;
    }

    if (cmd == "verify" && argc >= 3) {
        const std::string& path = args[2];
        VtexAsset vtex;
        if (LoadVtexFile(path, vtex)) {
            std::cout << "VTEX OK: " << vtex.width << "x" << vtex.height << " mips=" << vtex.mips.size()
                      << " bytes=" << vtex.data.size() << "\n";
            return 0;
        }
        MeshData mesh;
        std::uint32_t totalLods = 0;
        if (LoadVmeshLod(path, 0, mesh, &totalLods)) {
            std::cout << "VMSH OK: lods=" << totalLods << " verts=" << mesh.vertices.size()
                      << " tris=" << (mesh.indices.size() / 3) << "\n";
            return 0;
        }
        std::cerr << "Unrecognized or corrupt cooked asset: " << path << "\n";
        return 4;
    }

    if (cmd == "inspect-region" && argc >= 3) {
        RegionInspectSummary sum;
        if (!RegionArchive::InspectRegionFile(args[2], sum) || !sum.valid) {
            std::cerr << "Invalid or corrupt region file: " << args[2] << "\n";
            return 4;
        }
        std::cout << "VREG OK: region=(" << sum.regionX << "," << sum.regionZ << ") records=" << sum.recordCount
                  << " voxel=" << sum.voxelRecords << " entity=" << sum.entityRecords
                  << " terrain=" << sum.terrainRecords << "\n";
        return 0;
    }

    if (cmd == "migrate-region" && argc >= 4) {
        char* endPtr = nullptr;
        const unsigned long parsedVer = std::strtoul(args[3].c_str(), &endPtr, 10);
        if (args[3].empty() || !endPtr || *endPtr != '\0' || parsedVer == 0 || parsedVer > 0xFFFFFFul) {
            std::cerr << "Invalid target version: " << args[3] << "\n";
            return 1;
        }
        const std::uint32_t targetVer = static_cast<std::uint32_t>(parsedVer);
        RegionArchive archive;
        if (!archive.MigrateRegionFile(args[2], targetVer)) {
            std::cerr << "Failed to migrate region file: " << args[2] << "\n";
            return 5;
        }
        std::cout << "Migrated " << args[2] << " -> schema v" << targetVer << "\n";
        return 0;
    }

    std::cerr << "Invalid arguments\n";
    return 1;
}

} // namespace

#if defined(_WIN32)
int wmain(int argc, wchar_t** argv) {
    std::vector<std::string> utf8Args;
    utf8Args.reserve(static_cast<std::size_t>(argc));
    for (int i = 0; i < argc; ++i) {
        utf8Args.push_back(FileSystem::NormalizePath(std::filesystem::path(std::wstring(argv[i])).u8string()));
    }
    return RunCook(utf8Args);
}
#else
int main(int argc, char** argv) {
    std::vector<std::string> args;
    args.reserve(static_cast<std::size_t>(argc));
    for (int i = 0; i < argc; ++i) args.emplace_back(argv[i]);
    return RunCook(args);
}
#endif
