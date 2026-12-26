/**
 * @file StbImpl.cpp
 * @brief stb_image / stb_image_write / tinygltf 唯一实现编译单元
 * @details 集中定义实现宏，彻底杜绝多文件包含引发的重复符号链接错误
 */

#if defined(_MSC_VER)
#pragma warning(push, 0)
#else
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Weverything"
#endif

#define TINYGLTF_IMPLEMENTATION
#define STB_IMAGE_IMPLEMENTATION
#define STB_IMAGE_WRITE_IMPLEMENTATION
#define STB_TRUETYPE_IMPLEMENTATION
#define STBI_THREAD_LOCAL thread_local

#include <tiny_gltf.h>
#include <stb_truetype.h>

#if defined(_MSC_VER)
#pragma warning(pop)
#else
#pragma GCC diagnostic pop
#endif
