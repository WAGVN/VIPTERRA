/**
 * @file vipterra_cook.cpp
 * @brief VIPTERRA 离线资产烘焙与区域状态检查 CLI 工具（仅链接 vipterra_core，零 ImGui/编辑器依赖）
 */

#include "vipterra/asset/AssetManager.h"
#include "vipterra/asset/AssetPipeline.h"
#include "vipterra/asset/HdriLoader.h"
#include "vipterra/core/Log.h"
#include "vipterra/core/RegionPersistence.h"

#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

using namespace vipterra;

int main(int argc, char** argv) {
    Logger::Instance().SetMinLevel(LogLevel::Warn);

    if (argc < 2) {
        std::cout << "Usage:\n"
                  << "  vipterra_cook cook-tex <in.png> <out.vtex> [--format bc1|bc5|bc7] [--linear]\n"
                  << "  vipterra_cook cook-mesh <in.glb> <out.vmesh>\n"
                  << "  vipterra_cook verify <asset.vtex|asset.vmesh>\n"
                  << "  vipterra_cook inspect-region <file.vreg>\n"
                  << "  vipterra_cook migrate-region <file.vreg> <targetVer>\n";
        return 1;
    }

    const std::string cmd = argv[1];
    if (cmd == "cook-tex" && argc >= 4) {
        const std::string inPath = argv[2];
        const std::string outPath = argv[3];
        std::string fmtStr = "bc7";
        bool srgb = true;
        for (int i = 4; i < argc; ++i) {
            const std::string a = argv[i];
            if (a == "--format" && i + 1 < argc) fmtStr = argv[++i];
            else if (a == "--linear") srgb = false;
            else if (a == "--srgb") srgb = true;
        }
        VtexFormat fmt = srgb ? VtexFormat::BC7_UNORM_SRGB : VtexFormat::BC7_UNORM;
        if (fmtStr == "bc1") fmt = srgb ? VtexFormat::BC1_UNORM_SRGB : VtexFormat::BC1_UNORM;
        else if (fmtStr == "bc5") fmt = VtexFormat::BC5_UNORM;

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
        const std::string inPath = argv[2];
        const std::string outPath = argv[3];
        AssetManager assets;
        std::string err;
        auto gltf = assets.LoadGltf(inPath, &err);
        if (!gltf || gltf->primitives.empty()) {
            std::cerr << "Failed to load glTF: " << err << "\n";
            return 2;
        }
        if (!CookMeshToVmesh(gltf->primitives[0].mesh, outPath)) {
            std::cerr << "Failed to cook mesh: " << outPath << "\n";
            return 3;
        }
        std::cout << "Cooked " << outPath << " (3 QEM LODs)\n";
        return 0;
    }

    if (cmd == "verify" && argc >= 3) {
        const std::string path = argv[2];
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
        if (!RegionArchive::InspectRegionFile(argv[2], sum) || !sum.valid) {
            std::cerr << "Invalid or corrupt region file: " << argv[2] << "\n";
            return 4;
        }
        std::cout << "VREG OK: region=(" << sum.regionX << "," << sum.regionZ << ") records=" << sum.recordCount
                  << " voxel=" << sum.voxelRecords << " entity=" << sum.entityRecords
                  << " terrain=" << sum.terrainRecords << "\n";
        return 0;
    }

    if (cmd == "migrate-region" && argc >= 4) {
        const std::uint32_t targetVer = static_cast<std::uint32_t>(std::max(1, std::atoi(argv[3])));
        RegionArchive archive;
        if (!archive.MigrateRegionFile(argv[2], targetVer)) {
            std::cerr << "Failed to migrate region file: " << argv[2] << "\n";
            return 5;
        }
        std::cout << "Migrated " << argv[2] << " -> schema v" << targetVer << "\n";
        return 0;
    }

    std::cerr << "Invalid arguments\n";
    return 1;
}
