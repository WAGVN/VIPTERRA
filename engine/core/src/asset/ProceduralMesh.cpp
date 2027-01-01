/**
 * @file ProceduralMesh.cpp
 * @brief 程序化基础几何体与自动切线生成实现
 */

#include "vipterra/asset/ProceduralMesh.h"

#include <glm/gtc/constants.hpp>
#include <cmath>

namespace vipterra {

void ProceduralMesh::ComputeTangents(MeshData& mesh) {
    const std::size_t vCount = mesh.vertices.size();
    const std::size_t iCount = mesh.indices.size();
    if (vCount == 0 || iCount < 3) return;

    std::vector<Vec3> tanAccum(vCount, Vec3(0.0f));
    std::vector<Vec3> bitanAccum(vCount, Vec3(0.0f));

    // 遍历每个三角形，求解纹理 UV 梯度对应的世界/局部空间切线方向
    for (std::size_t i = 0; i + 2 < iCount; i += 3) {
        const std::uint32_t i0 = mesh.indices[i];
        const std::uint32_t i1 = mesh.indices[i + 1];
        const std::uint32_t i2 = mesh.indices[i + 2];
        if (i0 >= vCount || i1 >= vCount || i2 >= vCount) continue;

        const Vertex& v0 = mesh.vertices[i0];
        const Vertex& v1 = mesh.vertices[i1];
        const Vertex& v2 = mesh.vertices[i2];

        const Vec3 e1 = v1.position - v0.position;
        const Vec3 e2 = v2.position - v0.position;
        const Vec2 duv1 = v1.texCoord - v0.texCoord;
        const Vec2 duv2 = v2.texCoord - v0.texCoord;

        const float denom = duv1.x * duv2.y - duv2.x * duv1.y;
        if (std::fabs(denom) < 1e-8f) continue;

        const float r = 1.0f / denom;
        const Vec3 t = (e1 * duv2.y - e2 * duv1.y) * r;
        const Vec3 b = (e2 * duv1.x - e1 * duv2.x) * r;

        tanAccum[i0] += t; tanAccum[i1] += t; tanAccum[i2] += t;
        bitanAccum[i0] += b; bitanAccum[i1] += b; bitanAccum[i2] += b;
    }

    // 使用 Gram-Schmidt 对法线正交化，并计算副切线手性符号 w
    for (std::size_t i = 0; i < vCount; ++i) {
        const float nLen2 = glm::length2(mesh.vertices[i].normal);
        const Vec3 n = (nLen2 > 1e-12f) ? (mesh.vertices[i].normal * (1.0f / std::sqrt(nLen2))) : Vec3(0.0f, 1.0f, 0.0f);
        const Vec3& t = tanAccum[i];
        const Vec3 orthoRaw = t - n * glm::dot(n, t);
        const float orthoLen2 = glm::length2(orthoRaw);
        if (orthoLen2 < 1e-12f) {
            const Vec3 ref = (std::fabs(n.y) < 0.99f) ? Vec3(0.0f, 1.0f, 0.0f) : Vec3(1.0f, 0.0f, 0.0f);
            mesh.vertices[i].tangent = Vec4(glm::normalize(glm::cross(ref, n)), 1.0f);
            continue;
        }
        const Vec3 orthoT = orthoRaw * (1.0f / std::sqrt(orthoLen2));
        const float handedness = (glm::dot(glm::cross(n, orthoT), bitanAccum[i]) < 0.0f) ? -1.0f : 1.0f;
        mesh.vertices[i].tangent = Vec4(orthoT, handedness);
    }
}

MeshData ProceduralMesh::CreateCube(float size) {
    MeshData mesh;
    mesh.name = "Cube";
    const float h = size * 0.5f;

    // 6 个面各自拥有独立法线（硬边立方体），顶点顺序均为右手系 CCW
    struct FaceDef {
        Vec3 normal;
        Vec3 right;
        Vec3 up;
    };
    const FaceDef faces[6] = {
        { { 0,  0,  1}, { 1, 0,  0}, {0, 1,  0} }, // +Z 前
        { { 0,  0, -1}, {-1, 0,  0}, {0, 1,  0} }, // -Z 后
        { { 1,  0,  0}, { 0, 0, -1}, {0, 1,  0} }, // +X 右
        { {-1,  0,  0}, { 0, 0,  1}, {0, 1,  0} }, // -X 左
        { { 0,  1,  0}, { 1, 0,  0}, {0, 0, -1} }, // +Y 上
        { { 0, -1,  0}, { 1, 0,  0}, {0, 0,  1} }, // -Y 下
    };

    for (const auto& f : faces) {
        const std::uint32_t base = static_cast<std::uint32_t>(mesh.vertices.size());
        const Vec3 center = f.normal * h;
        const Vec3 r = f.right * h;
        const Vec3 u = f.up * h;

        mesh.vertices.push_back({ center - r - u, f.normal, {0.0f, 1.0f}, Vec4(f.right, 1.0f) });
        mesh.vertices.push_back({ center + r - u, f.normal, {1.0f, 1.0f}, Vec4(f.right, 1.0f) });
        mesh.vertices.push_back({ center + r + u, f.normal, {1.0f, 0.0f}, Vec4(f.right, 1.0f) });
        mesh.vertices.push_back({ center - r + u, f.normal, {0.0f, 0.0f}, Vec4(f.right, 1.0f) });

        mesh.indices.push_back(base + 0);
        mesh.indices.push_back(base + 1);
        mesh.indices.push_back(base + 2);
        mesh.indices.push_back(base + 0);
        mesh.indices.push_back(base + 2);
        mesh.indices.push_back(base + 3);
    }

    mesh.RecomputeBounds();
    return mesh;
}

MeshData ProceduralMesh::CreateSphere(float radius, int segments, int rings) {
    MeshData mesh;
    mesh.name = "Sphere";
    const float pi = glm::pi<float>();

    for (int y = 0; y <= rings; ++y) {
        const float v = static_cast<float>(y) / static_cast<float>(rings);
        const float theta = v * pi;
        const float sinT = std::sin(theta);
        const float cosT = std::cos(theta);

        for (int x = 0; x <= segments; ++x) {
            const float u = static_cast<float>(x) / static_cast<float>(segments);
            const float phi = u * glm::two_pi<float>();
            const float sinP = std::sin(phi);
            const float cosP = std::cos(phi);

            const Vec3 n(cosP * sinT, cosT, sinP * sinT);
            const Vec3 tangent(-sinP, 0.0f, cosP);
            mesh.vertices.push_back({
                n * radius,
                glm::normalize(n),
                {u, v},
                Vec4(glm::normalize(tangent), 1.0f)
            });
        }
    }

    const int stride = segments + 1;
    for (int y = 0; y < rings; ++y) {
        for (int x = 0; x < segments; ++x) {
            const std::uint32_t i0 = static_cast<std::uint32_t>(y * stride + x);
            const std::uint32_t i1 = i0 + 1;
            const std::uint32_t i2 = i0 + stride;
            const std::uint32_t i3 = i2 + 1;
            // 右手系外朝向 CCW 绕序
            mesh.indices.push_back(i0);
            mesh.indices.push_back(i1);
            mesh.indices.push_back(i2);
            mesh.indices.push_back(i1);
            mesh.indices.push_back(i3);
            mesh.indices.push_back(i2);
        }
    }

    mesh.RecomputeBounds();
    return mesh;
}

MeshData ProceduralMesh::CreatePlane(float width, float depth, float uvTiling) {
    MeshData mesh;
    mesh.name = "Plane";
    const float hw = width * 0.5f;
    const float hd = depth * 0.5f;
    const Vec3 n(0.0f, 1.0f, 0.0f);
    const Vec4 t(1.0f, 0.0f, 0.0f, 1.0f);

    mesh.vertices = {
        { {-hw, 0.0f,  hd}, n, {0.0f,     uvTiling}, t },
        { { hw, 0.0f,  hd}, n, {uvTiling, uvTiling}, t },
        { { hw, 0.0f, -hd}, n, {uvTiling, 0.0f    }, t },
        { {-hw, 0.0f, -hd}, n, {0.0f,     0.0f    }, t },
    };
    mesh.indices = {0, 1, 2, 0, 2, 3};
    mesh.RecomputeBounds();
    return mesh;
}

MeshData ProceduralMesh::CreateCylinder(float radius, float height, int segments) {
    MeshData mesh;
    mesh.name = "Cylinder";
    const float hh = height * 0.5f;

    // 侧面
    for (int i = 0; i <= segments; ++i) {
        const float u = static_cast<float>(i) / static_cast<float>(segments);
        const float angle = u * glm::two_pi<float>();
        const float c = std::cos(angle);
        const float s = std::sin(angle);
        const Vec3 n(c, 0.0f, s);
        const Vec4 t(-s, 0.0f, c, 1.0f);

        mesh.vertices.push_back({ {c * radius, -hh, s * radius}, n, {u, 1.0f}, t });
        mesh.vertices.push_back({ {c * radius,  hh, s * radius}, n, {u, 0.0f}, t });
    }
    for (int i = 0; i < segments; ++i) {
        const std::uint32_t i0 = static_cast<std::uint32_t>(i * 2);
        mesh.indices.push_back(i0 + 0);
        mesh.indices.push_back(i0 + 1);
        mesh.indices.push_back(i0 + 2);
        mesh.indices.push_back(i0 + 1);
        mesh.indices.push_back(i0 + 3);
        mesh.indices.push_back(i0 + 2);
    }

    // 顶盖
    const std::uint32_t topCenter = static_cast<std::uint32_t>(mesh.vertices.size());
    mesh.vertices.push_back({ {0.0f, hh, 0.0f}, {0, 1, 0}, {0.5f, 0.5f}, {1, 0, 0, 1} });
    for (int i = 0; i <= segments; ++i) {
        const float angle = (static_cast<float>(i) / segments) * glm::two_pi<float>();
        const float c = std::cos(angle);
        const float s = std::sin(angle);
        mesh.vertices.push_back({ {c * radius, hh, s * radius}, {0, 1, 0}, {c * 0.5f + 0.5f, s * 0.5f + 0.5f}, {1, 0, 0, 1} });
    }
    for (int i = 0; i < segments; ++i) {
        mesh.indices.push_back(topCenter);
        mesh.indices.push_back(topCenter + i + 2);
        mesh.indices.push_back(topCenter + i + 1);
    }

    // 底盖
    const std::uint32_t botCenter = static_cast<std::uint32_t>(mesh.vertices.size());
    mesh.vertices.push_back({ {0.0f, -hh, 0.0f}, {0, -1, 0}, {0.5f, 0.5f}, {1, 0, 0, 1} });
    for (int i = 0; i <= segments; ++i) {
        const float angle = (static_cast<float>(i) / segments) * glm::two_pi<float>();
        const float c = std::cos(angle);
        const float s = std::sin(angle);
        mesh.vertices.push_back({ {c * radius, -hh, s * radius}, {0, -1, 0}, {c * 0.5f + 0.5f, s * 0.5f + 0.5f}, {1, 0, 0, 1} });
    }
    for (int i = 0; i < segments; ++i) {
        mesh.indices.push_back(botCenter);
        mesh.indices.push_back(botCenter + i + 1);
        mesh.indices.push_back(botCenter + i + 2);
    }

    mesh.RecomputeBounds();
    return mesh;
}

MeshData ProceduralMesh::CreateCapsule(float radius, float halfHeight, int segments, int rings) {
    MeshData mesh;
    mesh.name = "Capsule";
    const float halfPi = glm::half_pi<float>();
    const int totalRings = rings * 2 + 1;

    for (int y = 0; y <= totalRings; ++y) {
        float yOffset = 0.0f;
        float theta = 0.0f;
        if (y <= rings) {
            // 上半球
            const float t = static_cast<float>(y) / static_cast<float>(rings);
            theta = t * halfPi;
            yOffset = halfHeight;
        } else {
            // 下半球
            const float t = static_cast<float>(y - rings - 1) / static_cast<float>(rings);
            theta = halfPi + t * halfPi;
            yOffset = -halfHeight;
        }

        const float sinT = std::sin(theta);
        const float cosT = std::cos(theta);
        const float v = static_cast<float>(y) / static_cast<float>(totalRings);

        for (int x = 0; x <= segments; ++x) {
            const float u = static_cast<float>(x) / static_cast<float>(segments);
            const float phi = u * glm::two_pi<float>();
            const float sinP = std::sin(phi);
            const float cosP = std::cos(phi);

            const Vec3 n(cosP * sinT, cosT, sinP * sinT);
            const Vec3 pos(n.x * radius, n.y * radius + yOffset, n.z * radius);
            const Vec3 tangent(-sinP, 0.0f, cosP);
            mesh.vertices.push_back({ pos, glm::normalize(n), {u, v}, Vec4(glm::normalize(tangent), 1.0f) });
        }
    }

    const int stride = segments + 1;
    for (int y = 0; y < totalRings; ++y) {
        for (int x = 0; x < segments; ++x) {
            const std::uint32_t i0 = static_cast<std::uint32_t>(y * stride + x);
            const std::uint32_t i1 = i0 + 1;
            const std::uint32_t i2 = i0 + stride;
            const std::uint32_t i3 = i2 + 1;
            mesh.indices.push_back(i0);
            mesh.indices.push_back(i1);
            mesh.indices.push_back(i2);
            mesh.indices.push_back(i1);
            mesh.indices.push_back(i3);
            mesh.indices.push_back(i2);
        }
    }

    mesh.RecomputeBounds();
    return mesh;
}

MeshData ProceduralMesh::CreateByType(PrimitiveMeshType type) {
    switch (type) {
        case PrimitiveMeshType::Cube:     return CreateCube(1.0f);
        case PrimitiveMeshType::Sphere:   return CreateSphere(0.5f, 32, 16);
        case PrimitiveMeshType::Plane:    return CreatePlane(10.0f, 10.0f, 4.0f);
        case PrimitiveMeshType::Cylinder: return CreateCylinder(0.5f, 1.0f, 24);
        case PrimitiveMeshType::Capsule:  return CreateCapsule(0.35f, 0.5f, 24, 8);
        default:                          return MeshData{};
    }
}

} // namespace vipterra
