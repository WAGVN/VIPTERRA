#pragma once
/**
 * @file MonumentAssetGen.h
 * @brief 《镜塔回响》原创程序化美术、HDRI、立体声配乐与音效生成器声明
 */

#include <string>

namespace vipterra::monument {

/// 生成 1024x512 晨昏青金静谧海天 HDRI (.hdr)
bool GenerateMonumentTwilightHdri(const std::string& outputPath);

/// 生成全部原创立体声背景配乐与 9 种交互 Foley 音效 (.wav)
bool GenerateMonumentAudioSuite(const std::string& outputDir);

/// 生成全部 16 套精雕细琢的多子构件 PBR .glb 模型
bool GenerateMonumentModels(const std::string& outputDir);

} // namespace vipterra::monument
