#pragma once
/**
 * @file ProceduralMesh.h
 * @brief 程序化基础几何体生成器（带完整法线、UV、切线与包围盒）
 */

#include "vipterra/asset/AssetTypes.h"
#include "vipterra/ecs/Components.h"

namespace vipterra {

class ProceduralMesh {
public:
    static MeshData CreateCube(float size = 1.0f);
    static MeshData CreateSphere(float radius = 0.5f, int segments = 32, int rings = 16);
    static MeshData CreatePlane(float width = 10.0f, float depth = 10.0f, float uvTiling = 1.0f);
    static MeshData CreateCylinder(float radius = 0.5f, float height = 1.0f, int segments = 24);
    static MeshData CreateCapsule(float radius = 0.35f, float halfHeight = 0.5f, int segments = 24, int rings = 8);

    /// 根据内建枚举生成对应网格
    static MeshData CreateByType(PrimitiveMeshType type);

    /// 为缺失切线的任意网格自动计算正交切线（基于 UV 梯度，兼容 MikkTSpace 手性约定）
    static void ComputeTangents(MeshData& mesh);
};

} // namespace vipterra
