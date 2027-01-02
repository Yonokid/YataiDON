// The math and the glTF readers are taken from gfx_bgfx/.
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <mutex>
#include <spdlog/spdlog.h>
#include <unordered_map>
#include <vector>

#include "../../../src/libs/gfx.h"
#include "../system/threads.h"
#include "gfx_citro3d.h"
#ifndef YATAIDON_HOST_BAKE
#include <3ds.h>
#endif

#define CGLTF_IMPLEMENTATION
#include <cgltf.h>

namespace {
    constexpr int MAX_MATERIAL_MAPS = 12;
    constexpr float GLTF_FRAMERATE = 60.0f;

    Mat4 mat4_identity() {
        return matrix_scale(1, 1, 1);
    }

    Mat4 from_gltf(const float* f) {
        Mat4 m;
        m.m0 = f[0], m.m1 = f[1], m.m2 = f[2], m.m3 = f[3];
        m.m4 = f[4], m.m5 = f[5], m.m6 = f[6], m.m7 = f[7];
        m.m8 = f[8], m.m9 = f[9], m.m10 = f[10], m.m11 = f[11];
        m.m12 = f[12], m.m13 = f[13], m.m14 = f[14], m.m15 = f[15];
        return m;
    }

    Mat4 matrix_transpose(const Mat4& m) {
        Mat4 r;
        r.m0 = m.m0, r.m1 = m.m4, r.m2 = m.m8, r.m3 = m.m12;
        r.m4 = m.m1, r.m5 = m.m5, r.m6 = m.m9, r.m7 = m.m13;
        r.m8 = m.m2, r.m9 = m.m6, r.m10 = m.m10, r.m11 = m.m14;
        r.m12 = m.m3, r.m13 = m.m7, r.m14 = m.m11, r.m15 = m.m15;
        return r;
    }

    // raymath MatrixInvert
    Mat4 matrix_invert(const Mat4& mat) {
        const float a00 = mat.m0, a01 = mat.m1, a02 = mat.m2, a03 = mat.m3;
        const float a10 = mat.m4, a11 = mat.m5, a12 = mat.m6, a13 = mat.m7;
        const float a20 = mat.m8, a21 = mat.m9, a22 = mat.m10, a23 = mat.m11;
        const float a30 = mat.m12, a31 = mat.m13, a32 = mat.m14, a33 = mat.m15;
        const float b00 = a00 * a11 - a01 * a10, b01 = a00 * a12 - a02 * a10, b02 = a00 * a13 - a03 * a10;
        const float b03 = a01 * a12 - a02 * a11, b04 = a01 * a13 - a03 * a11, b05 = a02 * a13 - a03 * a12;
        const float b06 = a20 * a31 - a21 * a30, b07 = a20 * a32 - a22 * a30, b08 = a20 * a33 - a23 * a30;
        const float b09 = a21 * a32 - a22 * a31, b10 = a21 * a33 - a23 * a31, b11 = a22 * a33 - a23 * a32;
        const float inv = 1.0f / (b00 * b11 - b01 * b10 + b02 * b09 + b03 * b08 - b04 * b07 + b05 * b06);
        Mat4 r;
        r.m0 = (a11 * b11 - a12 * b10 + a13 * b09) * inv;
        r.m1 = (-a01 * b11 + a02 * b10 - a03 * b09) * inv;
        r.m2 = (a31 * b05 - a32 * b04 + a33 * b03) * inv;
        r.m3 = (-a21 * b05 + a22 * b04 - a23 * b03) * inv;
        r.m4 = (-a10 * b11 + a12 * b08 - a13 * b07) * inv;
        r.m5 = (a00 * b11 - a02 * b08 + a03 * b07) * inv;
        r.m6 = (-a30 * b05 + a32 * b02 - a33 * b01) * inv;
        r.m7 = (a20 * b05 - a22 * b02 + a23 * b01) * inv;
        r.m8 = (a10 * b10 - a11 * b08 + a13 * b06) * inv;
        r.m9 = (-a00 * b10 + a01 * b08 - a03 * b06) * inv;
        r.m10 = (a30 * b04 - a31 * b02 + a33 * b00) * inv;
        r.m11 = (-a20 * b04 + a21 * b02 - a23 * b00) * inv;
        r.m12 = (-a10 * b09 + a11 * b07 - a12 * b06) * inv;
        r.m13 = (a00 * b09 - a01 * b07 + a02 * b06) * inv;
        r.m14 = (-a30 * b03 + a31 * b01 - a32 * b00) * inv;
        r.m15 = (a20 * b03 - a21 * b01 + a22 * b00) * inv;
        return r;
    }

    Vec3 v3_add(Vec3 a, Vec3 b) {
        return {a.x + b.x, a.y + b.y, a.z + b.z};
    }
    Vec3 v3_sub(Vec3 a, Vec3 b) {
        return {a.x - b.x, a.y - b.y, a.z - b.z};
    }
    Vec3 v3_mul(Vec3 a, Vec3 b) {
        return {a.x * b.x, a.y * b.y, a.z * b.z};
    }
    Vec3 v3_scale(Vec3 a, float s) {
        return {a.x * s, a.y * s, a.z * s};
    }
    float v3_dot(Vec3 a, Vec3 b) {
        return a.x * b.x + a.y * b.y + a.z * b.z;
    }
    Vec3 v3_cross(Vec3 a, Vec3 b) {
        return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
    }
    Vec3 v3_lerp(Vec3 a, Vec3 b, float t) {
        return v3_add(a, v3_scale(v3_sub(b, a), t));
    }
    Vec3 v3_normalize(Vec3 v) {
        const float len = std::sqrt(v3_dot(v, v));
        return len == 0.0f ? v : v3_scale(v, 1.0f / len);
    }
    // the 3x3 part of m (normal transforms)
    Vec3 v3_transform_dir(Vec3 v, const Mat4& m) {
        return {m.m0 * v.x + m.m4 * v.y + m.m8 * v.z, m.m1 * v.x + m.m5 * v.y + m.m9 * v.z,
                m.m2 * v.x + m.m6 * v.y + m.m10 * v.z};
    }

    // raymath QuaternionMultiply
    Vec4 quat_mul(Vec4 a, Vec4 b) {
        return {a.x * b.w + a.w * b.x + a.y * b.z - a.z * b.y, a.y * b.w + a.w * b.y + a.z * b.x - a.x * b.z,
                a.z * b.w + a.w * b.z + a.x * b.y - a.y * b.x, a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
    }

    // raymath Vector3RotateByQuaternion
    Vec3 quat_rotate(Vec3 v, Vec4 q) {
        return {v.x * (q.x * q.x + q.w * q.w - q.y * q.y - q.z * q.z) + v.y * (2 * q.x * q.y - 2 * q.w * q.z) +
                    v.z * (2 * q.x * q.z + 2 * q.w * q.y),
                v.x * (2 * q.w * q.z + 2 * q.x * q.y) + v.y * (q.w * q.w - q.x * q.x + q.y * q.y - q.z * q.z) +
                    v.z * (-2 * q.w * q.x + 2 * q.y * q.z),
                v.x * (-2 * q.w * q.y + 2 * q.x * q.z) + v.y * (2 * q.w * q.x + 2 * q.y * q.z) +
                    v.z * (q.w * q.w - q.x * q.x - q.y * q.y + q.z * q.z)};
    }

    // raymath QuaternionSlerp (with its nlerp for close rotations)
    Vec4 quat_slerp(Vec4 a, Vec4 b, float t) {
        float cos_half = a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w;
        if (cos_half < 0) {
            b = {-b.x, -b.y, -b.z, -b.w};
            cos_half = -cos_half;
        }
        if (std::fabs(cos_half) >= 1.0f) {
            return a;
        }
        if (cos_half > 0.95f) {
            Vec4 r{a.x + t * (b.x - a.x), a.y + t * (b.y - a.y), a.z + t * (b.z - a.z), a.w + t * (b.w - a.w)};
            float len = std::sqrt(r.x * r.x + r.y * r.y + r.z * r.z + r.w * r.w);
            len = len == 0.0f ? 1.0f : 1.0f / len;
            return {r.x * len, r.y * len, r.z * len, r.w * len};
        }
        const float half = std::acos(cos_half), sin_half = std::sqrt(1.0f - cos_half * cos_half);
        if (std::fabs(sin_half) < 0.000001f) {
            return {a.x * 0.5f + b.x * 0.5f, a.y * 0.5f + b.y * 0.5f, a.z * 0.5f + b.z * 0.5f, a.w * 0.5f + b.w * 0.5f};
        }
        const float ra = std::sin((1 - t) * half) / sin_half, rb = std::sin(t * half) / sin_half;
        return {a.x * ra + b.x * rb, a.y * ra + b.y * rb, a.z * ra + b.z * rb, a.w * ra + b.w * rb};
    }

    // raymath QuaternionToMatrix
    Mat4 quat_to_matrix(Vec4 q) {
        Mat4 r = mat4_identity();
        const float a2 = q.x * q.x, b2 = q.y * q.y, c2 = q.z * q.z;
        const float ac = q.x * q.z, ab = q.x * q.y, bc = q.y * q.z;
        const float ad = q.w * q.x, bd = q.w * q.y, cd = q.w * q.z;
        r.m0 = 1 - 2 * (b2 + c2);
        r.m1 = 2 * (ab + cd);
        r.m2 = 2 * (ac - bd);
        r.m4 = 2 * (ab - cd);
        r.m5 = 1 - 2 * (a2 + c2);
        r.m6 = 2 * (bc + ad);
        r.m8 = 2 * (ac + bd);
        r.m9 = 2 * (bc - ad);
        r.m10 = 1 - 2 * (a2 + b2);
        return r;
    }

    // raymath QuaternionFromMatrix
    Vec4 quat_from_matrix(const Mat4& m) {
        const float w4 = m.m0 + m.m5 + m.m10, x4 = m.m0 - m.m5 - m.m10;
        const float y4 = m.m5 - m.m0 - m.m10, z4 = m.m10 - m.m0 - m.m5;
        int biggest = 0;
        float big4 = w4;
        if (x4 > big4) {
            big4 = x4;
            biggest = 1;
        }
        if (y4 > big4) {
            big4 = y4;
            biggest = 2;
        }
        if (z4 > big4) {
            big4 = z4;
            biggest = 3;
        }
        const float val = std::sqrt(big4 + 1.0f) * 0.5f, mult = 0.25f / val;
        switch (biggest) {
        case 0:
            return {(m.m6 - m.m9) * mult, (m.m8 - m.m2) * mult, (m.m1 - m.m4) * mult, val};
        case 1:
            return {val, (m.m1 + m.m4) * mult, (m.m8 + m.m2) * mult, (m.m6 - m.m9) * mult};
        case 2:
            return {(m.m1 + m.m4) * mult, val, (m.m6 + m.m9) * mult, (m.m8 - m.m2) * mult};
        default:
            return {(m.m8 + m.m2) * mult, (m.m6 + m.m9) * mult, val, (m.m1 - m.m4) * mult};
        }
    }

    // raymath MatrixDecompose
    Transform matrix_decompose(const Mat4& mat) {
        constexpr float eps = 1e-9f;
        Transform t;
        t.translation = {mat.m12, mat.m13, mat.m14};
        Vec3 c[3] = {{mat.m0, mat.m1, mat.m2}, {mat.m4, mat.m5, mat.m6}, {mat.m8, mat.m9, mat.m10}};
        float stab = eps;
        for (const Vec3& v : c) {
            stab = std::max({stab, std::fabs(v.x), std::fabs(v.y), std::fabs(v.z)});
        }
        for (Vec3& v : c) {
            v = v3_scale(v, 1.0f / stab);
        }
        Vec3 scl;
        scl.x = std::sqrt(v3_dot(c[0], c[0]));
        if (scl.x > eps) {
            c[0] = v3_scale(c[0], 1.0f / scl.x);
        }
        c[1] = v3_sub(c[1], v3_scale(c[0], v3_dot(c[0], c[1])));
        scl.y = std::sqrt(v3_dot(c[1], c[1]));
        if (scl.y > eps) {
            c[1] = v3_scale(c[1], 1.0f / scl.y);
        }
        c[2] = v3_sub(c[2], v3_scale(c[0], v3_dot(c[0], c[2])));
        c[2] = v3_sub(c[2], v3_scale(c[1], v3_dot(c[1], c[2])));
        scl.z = std::sqrt(v3_dot(c[2], c[2]));
        if (scl.z > eps) {
            c[2] = v3_scale(c[2], 1.0f / scl.z);
        }
        if (v3_dot(c[0], v3_cross(c[1], c[2])) < 0) {
            scl = v3_scale(scl, -1.0f);
            for (Vec3& v : c) {
                v = v3_scale(v, -1.0f);
            }
        }
        t.scale = v3_scale(scl, stab);
        Mat4 rot = mat4_identity();
        rot.m0 = c[0].x, rot.m4 = c[1].x, rot.m8 = c[2].x;
        rot.m1 = c[0].y, rot.m5 = c[1].y, rot.m9 = c[2].y;
        rot.m2 = c[0].z, rot.m6 = c[1].z, rot.m10 = c[2].z;
        t.rotation = quat_from_matrix(rot);
        return t;
    }

    // scale, then rotation, then translation (raylib's bone matrix order)
    Mat4 transform_matrix(const Transform& t) {
        return matrix_multiply(
            matrix_multiply(matrix_scale(t.scale.x, t.scale.y, t.scale.z), quat_to_matrix(t.rotation)),
            matrix_translate(t.translation.x, t.translation.y, t.translation.z));
    }

    // ---- glTF ----

    // Reads `count` vec<n> floats of an attribute, normalizing integer data the way the accessor says.
    float* read_floats(const cgltf_accessor* acc, int n) {
        auto* out = static_cast<float*>(std::calloc(acc->count * n, sizeof(float)));
        cgltf_accessor_unpack_floats(acc, out, acc->count * n);
        return out;
    }

    Image load_gltf_image(const cgltf_image* img, const std::filesystem::path& dir) {
        if (!img) {
            return {};
        }
        if (img->buffer_view && img->buffer_view->buffer->data) {
            const auto* bytes =
                static_cast<const unsigned char*>(img->buffer_view->buffer->data) + img->buffer_view->offset;
            return load_image_from_memory({bytes, img->buffer_view->size});
        }
        if (img->uri && std::strncmp(img->uri, "data:", 5) != 0) {
            return load_image((dir / img->uri).string().c_str());
        }
        // ponytail: base64 data-URI images unsupported; the skins' .glb files embed buffer views
        spdlog::warn("MODEL: glTF data-URI images are not supported");
        return {};
    }

    BoneInfo* load_bones(const cgltf_skin& skin, unsigned& count) {
        count = static_cast<unsigned>(skin.joints_count);
        auto* bones = static_cast<BoneInfo*>(std::calloc(skin.joints_count, sizeof(BoneInfo)));
        for (size_t i = 0; i < skin.joints_count; i++) {
            const cgltf_node* node = skin.joints[i];
            if (node->name) {
                std::snprintf(bones[i].name, sizeof(bones[i].name), "%s", node->name);
            }
            // nearest ancestor that is also a joint (exporters put plain transform nodes between)
            bones[i].parent = -1;
            for (const cgltf_node* a = node->parent; a && bones[i].parent == -1; a = a->parent) {
                for (size_t j = 0; j < skin.joints_count; j++) {
                    if (skin.joints[j] == a) {
                        bones[i].parent = static_cast<int>(j);
                        break;
                    }
                }
            }
        }
        return bones;
    }

    struct GltfFile {
        cgltf_data* data = nullptr;
        explicit GltfFile(const char* path) {
            cgltf_options options{};
            if (cgltf_parse_file(&options, path, &data) != cgltf_result_success) {
                spdlog::warn("MODEL: [{}] Failed to load glTF data", path);
                data = nullptr;
            } else if (cgltf_load_buffers(&options, data, path) != cgltf_result_success) {
                spdlog::warn("MODEL: [{}] Failed to load glTF buffers", path);
                cgltf_free(data);
                data = nullptr;
            }
        }
        ~GltfFile() {
            if (data) {
                cgltf_free(data);
            }
        }
        GltfFile(const GltfFile&) = delete;
        GltfFile& operator=(const GltfFile&) = delete;
    };

    void load_primitive(Mesh& mesh, const cgltf_primitive& prim, const Mat4& world, const Mat4& world_normals) {
        for (size_t a = 0; a < prim.attributes_count; a++) {
            const cgltf_attribute& attr = prim.attributes[a];
            const cgltf_accessor* acc = attr.data;
            switch (attr.type) {
            case cgltf_attribute_type_position:
                if (acc->type == cgltf_type_vec3 && !mesh.vertices) {
                    mesh.vertexCount = static_cast<int>(acc->count);
                    mesh.vertices = read_floats(acc, 3);
                    for (int k = 0; k < mesh.vertexCount; k++) {
                        float* v = mesh.vertices + k * 3;
                        const Vec3 t = vector3_transform({v[0], v[1], v[2]}, world);
                        v[0] = t.x, v[1] = t.y, v[2] = t.z;
                    }
                }
                break;
            case cgltf_attribute_type_normal:
                if (acc->type == cgltf_type_vec3 && !mesh.normals) {
                    mesh.normals = read_floats(acc, 3);
                    for (size_t k = 0; k < acc->count; k++) {
                        float* n = mesh.normals + k * 3;
                        const Vec3 t = vector3_transform({n[0], n[1], n[2]}, world_normals);
                        n[0] = t.x, n[1] = t.y, n[2] = t.z;
                    }
                }
                break;
            case cgltf_attribute_type_texcoord:
                if (acc->type == cgltf_type_vec2 && attr.index <= 1) {
                    float*& dst = attr.index == 0 ? mesh.texcoords : mesh.texcoords2;
                    if (!dst) {
                        dst = read_floats(acc, 2);
                    }
                }
                break;
            case cgltf_attribute_type_color:
                if ((acc->type == cgltf_type_vec3 || acc->type == cgltf_type_vec4) && !mesh.colors) {
                    const int n = acc->type == cgltf_type_vec4 ? 4 : 3;
                    mesh.colors = static_cast<unsigned char*>(std::malloc(acc->count * 4));
                    for (size_t k = 0; k < acc->count; k++) {
                        unsigned char* c = mesh.colors + k * 4;
                        c[3] = 255;
                        if (acc->component_type == cgltf_component_type_r_32f) {
                            float f[4] = {};
                            cgltf_accessor_read_float(acc, k, f, n);
                            for (int i = 0; i < n; i++) {
                                c[i] = static_cast<unsigned char>(f[i] * 255.0f); // truncated, as raylib
                            }
                        } else {
                            cgltf_uint u[4] = {};
                            cgltf_accessor_read_uint(acc, k, u, n);
                            const bool wide = acc->component_type == cgltf_component_type_r_16u;
                            for (int i = 0; i < n; i++) {
                                c[i] = wide ? static_cast<unsigned char>(static_cast<float>(u[i]) / 65535.0f * 255.0f)
                                            : static_cast<unsigned char>(u[i]);
                            }
                        }
                    }
                }
                break;
            case cgltf_attribute_type_joints:
                if (acc->type == cgltf_type_vec4 && !mesh.boneIndices) {
                    mesh.boneIndices = static_cast<unsigned char*>(std::calloc(acc->count * 4, 1));
                    for (size_t k = 0; k < acc->count; k++) {
                        cgltf_uint u[4] = {};
                        cgltf_accessor_read_uint(acc, k, u, 4);
                        for (int i = 0; i < 4; i++) {
                            mesh.boneIndices[k * 4 + i] = static_cast<unsigned char>(u[i]); // raylib's u8 bone ids
                        }
                    }
                }
                break;
            case cgltf_attribute_type_weights:
                if (acc->type == cgltf_type_vec4 && !mesh.boneWeights) {
                    mesh.boneWeights = read_floats(acc, 4);
                }
                break;
            default:
                break;
            }
        }
        if (prim.indices && prim.indices->buffer_view) {
            const cgltf_accessor* acc = prim.indices;
            mesh.triangleCount = static_cast<int>(acc->count) / 3;
            mesh.indices = static_cast<unsigned short*>(std::malloc(acc->count * sizeof(unsigned short)));
            for (size_t k = 0; k < acc->count; k++) {
                mesh.indices[k] =
                    static_cast<unsigned short>(cgltf_accessor_read_index(acc, k)); // u32 truncated, as raylib
            }
        } else {
            mesh.triangleCount = mesh.vertexCount / 3;
        }
    }

    Material default_material() {
        Material m;
        m.maps = static_cast<MaterialMap*>(std::calloc(MAX_MATERIAL_MAPS, sizeof(MaterialMap)));
        m.maps[material_map::DIFFUSE].color = Color::WHITE;
        return m;
    }

    // raylib GetPoseAtTimeGLTF, step and linear only
    template<int N>
    void sample_channel(const cgltf_animation_channel* ch, float time, float* out) {
        if (!ch) {
            return;
        }
        const cgltf_accessor* input = ch->sampler->input;
        const cgltf_accessor* output = ch->sampler->output;
        if (output->component_type != cgltf_component_type_r_32f || input->count == 0) {
            return;
        }
        float t0 = 0.0f, t1 = 0.0f;
        int key = 0;
        bool found = false;
        for (int i = 0; i + 1 < static_cast<int>(input->count); i++) {
            cgltf_accessor_read_float(input, i, &t0, 1);
            cgltf_accessor_read_float(input, i + 1, &t1, 1);
            if (t0 <= time && time < t1) {
                key = i;
                found = true;
                break;
            }
        }
        if (!found && input->count >= 2) {
            key = static_cast<int>(input->count) - 2;
            float first = 0.0f;
            cgltf_accessor_read_float(input, 0, &first, 1);
            if (time < first) {
                key = 0;
            }
            cgltf_accessor_read_float(input, key, &t0, 1);
            cgltf_accessor_read_float(input, key + 1, &t1, 1);
        }
        // ponytail: cubic-spline channels sample as step; animations.glb is all LINEAR
        const bool step = ch->sampler->interpolation != cgltf_interpolation_type_linear ||
                          std::fabs(t1 - t0) <= 0.000001f * std::max(1.0f, std::max(std::fabs(t0), std::fabs(t1))) ||
                          input->count < 2;
        float a[4] = {}, b[4] = {};
        cgltf_accessor_read_float(output, key, a, N);
        if (step) {
            std::memcpy(out, a, N * sizeof(float));
            return;
        }
        cgltf_accessor_read_float(output, key + 1, b, N);
        const float t = std::clamp((time - t0) / std::max(t1 - t0, 0.000001f), 0.0f, 1.0f);
        if constexpr (N == 4) {
            const Vec4 q = quat_slerp({a[0], a[1], a[2], a[3]}, {b[0], b[1], b[2], b[3]}, t);
            out[0] = q.x, out[1] = q.y, out[2] = q.z, out[3] = q.w;
        } else {
            for (int i = 0; i < N; i++) {
                out[i] = a[i] + t * (b[i] - a[i]);
            }
        }
    }

    // raylib BuildPoseFromParentJoints: local joint transforms to model space
    void build_pose_from_parents(const BoneInfo* bones, int count, Transform* t) {
        for (int i = 0; i < count; i++) {
            const int p = bones[i].parent;
            if (p < 0 || p > i) {
                continue; // root, or not topologically sorted (raylib skips those too)
            }
            t[i].rotation = quat_mul(t[p].rotation, t[i].rotation);
            t[i].scale = v3_mul(t[i].scale, t[p].scale);
            t[i].translation =
                v3_add(quat_rotate(v3_mul(t[i].translation, t[p].scale), t[p].rotation), t[p].translation);
        }
    }
} // namespace

#ifndef YATAIDON_HOST_BAKE
namespace {
    std::mutex anim_mutex;
    std::unordered_map<const ModelAnimation*, unsigned char*> pose_blocks;
    std::unordered_map<const Mat4*, std::vector<Mat4>> inverse_binds;
} // namespace
#endif

Model load_model(const char* path) {
    Model model;
    model.transform = mat4_identity();
    GltfFile file(path);
    const cgltf_data* data = file.data;
    if (!data) {
        return model;
    }

    for (size_t i = 0; i < data->nodes_count; i++) {
        if (const cgltf_mesh* mesh = data->nodes[i].mesh) {
            for (size_t p = 0; p < mesh->primitives_count; p++) {
                if (mesh->primitives[p].has_draco_mesh_compression) {
                    spdlog::warn("MODEL: [{}] Draco compression is not supported", path);
                    return model;
                }
                model.meshCount += mesh->primitives[p].type == cgltf_primitive_type_triangles;
            }
        }
    }
    model.meshes = static_cast<Mesh*>(std::calloc(std::max(model.meshCount, 1), sizeof(Mesh)));
    model.meshMaterial = static_cast<int*>(std::calloc(std::max(model.meshCount, 1), sizeof(int)));

    // material 0 is the default one; glTF material i is i + 1
    const std::filesystem::path dir = std::filesystem::path(path).parent_path();
    model.materialCount = static_cast<int>(data->materials_count) + 1;
    model.materials = static_cast<Material*>(std::calloc(model.materialCount, sizeof(Material)));
    model.materials[0] = default_material();
    for (size_t i = 0; i < data->materials_count; i++) {
        Material& mat = model.materials[i + 1];
        mat = default_material();
        const cgltf_material& src = data->materials[i];
        if (!src.has_pbr_metallic_roughness) {
            continue;
        }
        const cgltf_pbr_metallic_roughness& pbr = src.pbr_metallic_roughness;
        if (pbr.base_color_texture.texture) {
            Image img = load_gltf_image(pbr.base_color_texture.texture->image, dir);
            if (img.data) {
#ifndef YATAIDON_HOST_BAKE
                img.mipmaps = gfx_citro3d::MODEL_PICTURE;
#endif
                mat.maps[material_map::DIFFUSE].texture = load_texture_from_image(img);
                retain_texture_pixels(mat.maps[material_map::DIFFUSE].texture, img);
                unload_image(img);
            }
        }
        Color& c = mat.maps[material_map::DIFFUSE].color;
        c = Color(
            static_cast<uint8_t>(pbr.base_color_factor[0] * 255), static_cast<uint8_t>(pbr.base_color_factor[1] * 255),
            static_cast<uint8_t>(pbr.base_color_factor[2] * 255), static_cast<uint8_t>(pbr.base_color_factor[3] * 255));
    }

    const cgltf_skin* skin = data->skins_count > 0 ? &data->skins[0] : nullptr;
    int mesh_index = 0;
    for (size_t i = 0; i < data->nodes_count; i++) {
        const cgltf_node* node = &data->nodes[i];
        if (!node->mesh) {
            continue;
        }
        float wt[16];
        cgltf_node_transform_world(node, wt);
        const Mat4 world = from_gltf(wt);
        const Mat4 world_normals = matrix_transpose(matrix_invert(world));
        for (size_t p = 0; p < node->mesh->primitives_count; p++) {
            const cgltf_primitive& prim = node->mesh->primitives[p];
            if (prim.type != cgltf_primitive_type_triangles) {
                continue;
            }
            Mesh& mesh = model.meshes[mesh_index];
            load_primitive(mesh, prim, world, world_normals);
            if (prim.material) {
                model.meshMaterial[mesh_index] = static_cast<int>(prim.material - data->materials) + 1;
            }
            // a rigid mesh parented to a joint follows that joint
            if (skin && !mesh.boneIndices && node->parent && !node->parent->mesh) {
                for (size_t j = 0; j < skin->joints_count; j++) {
                    if (skin->joints[j] == node->parent) {
                        mesh.boneIndices = static_cast<unsigned char*>(std::calloc(mesh.vertexCount * 4, 1));
                        mesh.boneWeights = static_cast<float*>(std::calloc(mesh.vertexCount * 4, sizeof(float)));
                        for (int v = 0; v < mesh.vertexCount; v++) {
                            mesh.boneIndices[v * 4] = static_cast<unsigned char>(j);
                            mesh.boneWeights[v * 4] = 1.0f;
                        }
                        break;
                    }
                }
            }
            mesh_index++;
        }
    }

    if (skin) {
        model.skeleton.bones = load_bones(*skin, model.skeleton.boneCount);
        model.skeleton.bindPose = static_cast<Transform*>(std::calloc(model.skeleton.boneCount, sizeof(Transform)));
        for (unsigned i = 0; i < model.skeleton.boneCount; i++) {
            float m[16] = {};
            Mat4 bind;
            if (skin->inverse_bind_matrices && skin->inverse_bind_matrices->count >= skin->joints_count &&
                cgltf_accessor_read_float(skin->inverse_bind_matrices, i, m, 16)) {
                bind = matrix_invert(from_gltf(m));
            } else {
                cgltf_node_transform_world(skin->joints[i], m);
                bind = from_gltf(m);
            }
            model.skeleton.bindPose[i] = matrix_decompose(bind);
        }
        if (model.skeleton.boneCount > 0) {
            model.currentPose = static_cast<Transform*>(std::calloc(model.skeleton.boneCount, sizeof(Transform)));
            model.boneMatrices = static_cast<Mat4*>(std::calloc(model.skeleton.boneCount, sizeof(Mat4)));
            for (unsigned b = 0; b < model.skeleton.boneCount; b++) {
                model.boneMatrices[b] = mat4_identity();
            }
        }
    }
    for (int m = 0; m < model.meshCount; m++) {
        model.meshes[m].boneCount = static_cast<int>(model.skeleton.boneCount);
        gfx_citro3d::upload_mesh(model.meshes[m]);
    }
    return model;
}

void unload_model(Model model) {
#ifndef YATAIDON_HOST_BAKE
    {
        gfx_citro3d::finish_poses();
        std::scoped_lock lock(anim_mutex);
        inverse_binds.erase(model.boneMatrices);
    }
#endif
    for (int i = 0; i < model.meshCount; i++) {
        Mesh& mesh = model.meshes[i];
        gfx_citro3d::unload_mesh(mesh);
        for (void* p :
             {static_cast<void*>(mesh.vertices), static_cast<void*>(mesh.texcoords),
              static_cast<void*>(mesh.texcoords2), static_cast<void*>(mesh.normals), static_cast<void*>(mesh.tangents),
              static_cast<void*>(mesh.colors), static_cast<void*>(mesh.indices), static_cast<void*>(mesh.boneIndices),
              static_cast<void*>(mesh.boneWeights), static_cast<void*>(mesh.animVertices),
              static_cast<void*>(mesh.animNormals)}) {
            std::free(p);
        }
    }
    // Unlike raylib, the model owns the textures its materials hold when it is unloaded (the
    // game swaps its own in and clears shared ones, e.g. Chara3D's face sheet, beforehand).
    for (int i = 0; i < model.materialCount; i++) {
        if (model.materials[i].maps) {
            unload_texture(model.materials[i].maps[material_map::DIFFUSE].texture);
            std::free(model.materials[i].maps);
        }
    }
    for (void* p : {reinterpret_cast<void*>(model.meshes), reinterpret_cast<void*>(model.materials),
                    reinterpret_cast<void*>(model.meshMaterial), reinterpret_cast<void*>(model.skeleton.bones),
                    reinterpret_cast<void*>(model.skeleton.bindPose), reinterpret_cast<void*>(model.currentPose),
                    reinterpret_cast<void*>(model.boneMatrices)}) {
        std::free(p);
    }
}

// As gfx_bgfx/gltf.cpp's load_model_animations; used by tools/bake_animations.cpp.
ModelAnimation* load_gltf_animations(const char* path, int* count) {
    *count = 0;
    GltfFile file(path);
    const cgltf_data* data = file.data;
    if (!data || data->skins_count == 0 || data->animations_count == 0) {
        return nullptr;
    }
    const cgltf_skin& skin = data->skins[0];
    const size_t joints = skin.joints_count;

    // transforms of the plain (non-joint) nodes above each joint, which raylib bakes into its pose
    std::vector<Mat4> ext_offset(joints, mat4_identity());
    for (size_t k = 0; k < joints; k++) {
        for (const cgltf_node* n = skin.joints[k]->parent; n; n = n->parent) {
            if (std::find(skin.joints, skin.joints + joints, n) != skin.joints + joints) {
                break;
            }
            const Transform t{{n->translation[0], n->translation[1], n->translation[2]},
                              {n->rotation[0], n->rotation[1], n->rotation[2], n->rotation[3]},
                              {n->scale[0], n->scale[1], n->scale[2]}};
            ext_offset[k] = matrix_multiply(ext_offset[k], transform_matrix(t));
        }
    }

    auto* anims = static_cast<ModelAnimation*>(std::calloc(data->animations_count, sizeof(ModelAnimation)));
    struct Channels {
        const cgltf_animation_channel *translate = nullptr, *rotate = nullptr, *scale = nullptr;
    };
    for (size_t a = 0; a < data->animations_count; a++) {
        const cgltf_animation& src = data->animations[a];
        ModelAnimation& anim = anims[a];
        BoneInfo* bones = load_bones(skin, anim.boneCount);
        std::vector<Channels> channels(joints);
        float duration = 0.0f;
        for (size_t c = 0; c < src.channels_count; c++) {
            const cgltf_animation_channel& ch = src.channels[c];
            const auto* it = std::find(skin.joints, skin.joints + joints, ch.target_node);
            if (it == skin.joints + joints) {
                continue;
            }
            Channels& bc = channels[it - skin.joints];
            if (ch.target_path == cgltf_animation_path_type_translation) {
                bc.translate = &ch;
            } else if (ch.target_path == cgltf_animation_path_type_rotation) {
                bc.rotate = &ch;
            } else if (ch.target_path == cgltf_animation_path_type_scale) {
                bc.scale = &ch;
            }
            float end = 0.0f;
            if (ch.sampler->input->count > 0 &&
                cgltf_accessor_read_float(ch.sampler->input, ch.sampler->input->count - 1, &end, 1)) {
                duration = std::max(duration, end);
            }
        }
        if (src.name) {
            std::snprintf(anim.name, sizeof(anim.name), "%s", src.name);
        }
        anim.keyframeCount = static_cast<int>(duration * GLTF_FRAMERATE) + 1;
        anim.keyframePoses = static_cast<Transform**>(std::calloc(anim.keyframeCount, sizeof(Transform*)));
        for (int f = 0; f < anim.keyframeCount; f++) {
            Transform* pose = anim.keyframePoses[f] = static_cast<Transform*>(std::calloc(joints, sizeof(Transform)));
            const float time = static_cast<float>(f) / GLTF_FRAMERATE;
            for (size_t k = 0; k < joints; k++) {
                const cgltf_node* j = skin.joints[k];
                float tr[3] = {j->translation[0], j->translation[1], j->translation[2]};
                float rot[4] = {j->rotation[0], j->rotation[1], j->rotation[2], j->rotation[3]};
                float sc[3] = {j->scale[0], j->scale[1], j->scale[2]};
                sample_channel<3>(channels[k].translate, time, tr);
                sample_channel<4>(channels[k].rotate, time, rot);
                sample_channel<3>(channels[k].scale, time, sc);
                const Transform local{{tr[0], tr[1], tr[2]}, {rot[0], rot[1], rot[2], rot[3]}, {sc[0], sc[1], sc[2]}};
                pose[k] = matrix_decompose(matrix_multiply(transform_matrix(local), ext_offset[k]));
            }
            build_pose_from_parents(bones, static_cast<int>(anim.boneCount), pose);
        }
        std::free(bones);
    }
    *count = static_cast<int>(data->animations_count);
    return anims;
}

#ifndef YATAIDON_HOST_BAKE
// Poses come baked as <name>.c3anim beside the .glb (tools/bake_animations.cpp). The file is read in one piece into
// linear memory and the clips' frames point into it.

ModelAnimation* load_model_animations(const char* path, int* count) {
    *count = 0;
    std::filesystem::path baked(path);
    baked.replace_extension(".c3anim");
    FILE* file = std::fopen(baked.string().c_str(), "rb");
    if (file == nullptr) {
        return nullptr;
    }
    struct Header {
        char magic[4];
        uint32_t version, clips;
    } header{};
    std::fseek(file, 0, SEEK_END);
    const long size = std::ftell(file);
    std::fseek(file, 0, SEEK_SET);
    if (size < static_cast<long>(sizeof(Header)) || std::fread(&header, sizeof(header), 1, file) != 1 ||
        std::memcmp(header.magic, "C3AN", 4) != 0 || header.version != 2 || header.clips == 0) {
        std::fclose(file);
        spdlog::warn("MODEL: [{}] not a baked animation file", baked.string());
        return nullptr;
    }
    const size_t block_size = static_cast<size_t>(size);
    auto* const block = static_cast<unsigned char*>(linearAlloc(block_size));
    if (block == nullptr) {
        std::fclose(file);
        spdlog::warn("MODEL: no linear memory for {} kB of animation poses", block_size / 1024);
        return nullptr;
    }
    std::memcpy(block, &header, sizeof(header));
    const bool read =
        std::fread(block + sizeof(header), 1, block_size - sizeof(header), file) == block_size - sizeof(header);
    std::fclose(file);
    if (!read) {
        linearFree(block);
        return nullptr;
    }
    struct Clip {
        char name[32];
        int32_t frames;
        uint32_t bones;
    };
    const auto* clips = reinterpret_cast<const Clip*>(block + sizeof(header));
    // Every second frame is stored (and the last): frame f shows sample f / 2, the last frame the last sample.
    const auto samples_of = [](int frames) { return frames / 2 + 1; };
    // The whole table is held against the file's size before anything points into the block. 64 bits: a damaged
    // count must not wrap round to one that fits.
    uint64_t needed = sizeof(header) + uint64_t{sizeof(Clip)} * header.clips;
    bool fits = needed <= block_size;
    for (uint32_t c = 0; c < header.clips && fits; c++) {
        const uint64_t room = (block_size - needed) / sizeof(Transform);
        const uint64_t poses = clips[c].frames > 0 ? uint64_t{clips[c].bones} * samples_of(clips[c].frames) : 0;
        fits = poses > 0 && poses <= room;
        needed += fits ? poses * sizeof(Transform) : 0;
    }
    if (!fits) {
        linearFree(block);
        spdlog::warn("MODEL: [{}] is damaged or cut short", baked.string());
        return nullptr;
    }
    size_t at = sizeof(header) + sizeof(Clip) * header.clips;
    auto* anims = static_cast<ModelAnimation*>(std::calloc(header.clips, sizeof(ModelAnimation)));
    for (uint32_t c = 0; c < header.clips; c++) {
        ModelAnimation& anim = anims[c];
        std::memcpy(anim.name, clips[c].name, sizeof(anim.name));
        anim.name[sizeof(anim.name) - 1] = '\0';
        anim.boneCount = clips[c].bones;
        anim.keyframeCount = clips[c].frames;
        anim.keyframePoses = static_cast<Transform**>(std::calloc(anim.keyframeCount, sizeof(Transform*)));
        const int frames = anim.keyframeCount;
        const int samples = samples_of(frames);
        for (int f = 0; f < frames; f++) {
            const int sample = f == frames - 1 ? samples - 1 : f / 2;
            anim.keyframePoses[f] =
                reinterpret_cast<Transform*>(block + at + sizeof(Transform) * anim.boneCount * sample);
        }
        at += sizeof(Transform) * anim.boneCount * samples;
    }
    std::scoped_lock lock(anim_mutex);
    pose_blocks[anims] = block;
    *count = static_cast<int>(header.clips);
    return anims;
}

// The frames of a baked file lie in its block; those of a copy (a character whose bones stand in another order) are
// freed one by one.
void unload_model_animations(ModelAnimation* anims, int count) {
    if (!anims) {
        return;
    }
    unsigned char* block = nullptr;
    {
        std::scoped_lock lock(anim_mutex);
        if (const auto found = pose_blocks.find(anims); found != pose_blocks.end()) {
            block = found->second;
            pose_blocks.erase(found);
        }
    }
    for (int a = 0; a < count; a++) {
        for (int f = 0; block == nullptr && f < anims[a].keyframeCount && anims[a].keyframePoses; f++) {
            std::free(anims[a].keyframePoses[f]);
        }
        std::free(anims[a].keyframePoses);
    }
    if (block != nullptr) {
        linearFree(block);
    }
    std::free(anims);
}

namespace {
    using Bones = std::vector<std::array<float, 12>>;
    constexpr float NORMAL_LENGTH = 50.0f;

    void pose_vertices(const Model& model, const Bones& bones, std::vector<gfx_citro3d::PosedMesh>& posed) {
        posed.clear();
        for (int index = 0; index < model.meshCount; index++) {
            const Mesh& mesh = model.meshes[index];
            if (!mesh.boneWeights || !mesh.boneIndices || mesh.vertexCount <= 0) {
                continue;
            }
            gfx_citro3d::Vertex3D* out = gfx_citro3d::begin_mesh_pose(mesh.vaoId);
            if (!out) {
                continue;
            }
            float lower[3] = {1e9f, 1e9f, 1e9f}, upper[3] = {-1e9f, -1e9f, -1e9f};
            const float *p = mesh.vertices, *n = mesh.normals, *w = mesh.boneWeights;
            const unsigned char* joint = mesh.boneIndices;
            for (int v = 0; v < mesh.vertexCount; v++, out++, p += 3, w += 4, joint += 4) {
                // Most vertices hang on one bone: its matrix serves as it is. Otherwise the matrices are mixed by
                // weight.
                float mixed[12];
                const float* m = mixed;
                if (w[0] > 0.998f && joint[0] < bones.size()) {
                    m = bones[joint[0]].data();
                } else {
                    std::fill_n(mixed, 12, 0.0f);
                    for (int j = 0; j < 4; j++) {
                        if (w[j] == 0.0f || joint[j] >= bones.size()) {
                            continue;
                        }
                        const float* b = bones[joint[j]].data();
                        for (int k = 0; k < 12; k++) {
                            mixed[k] += b[k] * w[j];
                        }
                    }
                }
                const float x = m[0] * p[0] + m[1] * p[1] + m[2] * p[2] + m[3];
                const float y = m[4] * p[0] + m[5] * p[1] + m[6] * p[2] + m[7];
                const float z = m[8] * p[0] + m[9] * p[1] + m[10] * p[2] + m[11];
                out->x = x, out->y = y, out->z = z;
                lower[0] = std::min(lower[0], x), upper[0] = std::max(upper[0], x);
                lower[1] = std::min(lower[1], y), upper[1] = std::max(upper[1], y);
                lower[2] = std::min(lower[2], z), upper[2] = std::max(upper[2], z);
                if (n) {
                    // Shorter than a byte's range, so that a bone that stretches cannot overflow it (the go-go clips
                    // make the arms 2.38 times as long); only the direction counts.
                    out->nx = static_cast<signed char>((m[0] * n[0] + m[1] * n[1] + m[2] * n[2]) * NORMAL_LENGTH);
                    out->ny = static_cast<signed char>((m[4] * n[0] + m[5] * n[1] + m[6] * n[2]) * NORMAL_LENGTH);
                    out->nz = static_cast<signed char>((m[8] * n[0] + m[9] * n[1] + m[10] * n[2]) * NORMAL_LENGTH);
                    n += 3;
                }
            }
            gfx_citro3d::written_mesh_pose(mesh.vaoId);
            posed.push_back({mesh.vaoId, {lower[0], lower[1], lower[2]}, {upper[0], upper[1], upper[2]}});
        }
    }

    struct PoseJob {
        Model model;
        Bones bones;
        std::vector<gfx_citro3d::PosedMesh> posed; // the result, shown by the main thread
        enum {
            FREE,
            AT_WORK,
            READY
        } state = FREE; // under pose_mutex
    };
    constexpr int POSE_THREADS = 2;
    PoseJob pose_jobs[6];
    std::mutex pose_mutex;
    std::condition_variable pose_wanted, pose_finished;
    std::deque<PoseJob*> pose_queue; // under pose_mutex
    int pose_threads = 0;            // under pose_mutex; -1: none to be had, poses are made where they are asked for
    std::atomic<int> poses_open{0};

    void pose_main(void*) {
        for (;;) {
            PoseJob* job = nullptr;
            {
                std::unique_lock lock(pose_mutex);
                pose_wanted.wait(lock, [] { return !pose_queue.empty() || yataidon_3ds_closing(); });
                if (pose_queue.empty()) {
                    return;
                }
                job = pose_queue.front();
                pose_queue.pop_front();
            }
            try {
                pose_vertices(job->model, job->bones, job->posed);
            } catch (const std::bad_alloc&) { // the pose before stays; out of this thread it would end the program
            }
            {
                std::scoped_lock lock(pose_mutex);
                job->state = PoseJob::READY;
            }
            pose_finished.notify_all();
        }
    }

    PoseJob* take_pose_job() {
        std::scoped_lock lock(pose_mutex);
        if (pose_threads == 0) {
            // Above the threads that decode sound (0x1C), which work in bursts of up to 45 ms and are 1.5 s ahead: a
            // frame waited for those. Below the mixer (0x1A), which has 29 ms.
            for (int i = 0; i < POSE_THREADS; i++) {
                pose_threads += yataidon_3ds_start_lasting_thread(pose_main, 16 * 1024, 0x1B, 2 + i, 2 + i, nullptr);
            }
            yataidon_3ds_at_closing([] {
                std::scoped_lock wake(pose_mutex);
                pose_wanted.notify_all();
            });
            if (pose_threads == 0) {
                pose_threads = -1;
            }
        }
        if (pose_threads < 0) {
            return nullptr;
        }
        for (PoseJob& job : pose_jobs) {
            if (job.state == PoseJob::FREE) {
                job.state = PoseJob::AT_WORK;
                poses_open++;
                return &job;
            }
        }
        return nullptr;
    }

    void start_pose_job(PoseJob& job) {
        {
            std::scoped_lock lock(pose_mutex);
            pose_queue.push_back(&job);
        }
        pose_wanted.notify_one();
    }

    // pose_mutex held, main thread.
    void show_ready() {
        for (PoseJob& job : pose_jobs) {
            if (job.state == PoseJob::READY) {
                for (const gfx_citro3d::PosedMesh& mesh : job.posed) {
                    gfx_citro3d::show_mesh_pose(mesh);
                }
                job.model = {};
                job.state = PoseJob::FREE;
                poses_open--;
            }
        }
    }

    // Until this character's last pose, if one is in the making, is done and shown.
    void finish_pose_of(const Mat4* bone_matrices) {
        if (poses_open.load(std::memory_order_acquire) == 0) {
            return;
        }
        std::unique_lock lock(pose_mutex);
        pose_finished.wait(lock, [&] {
            return std::ranges::none_of(pose_jobs, [&](const PoseJob& job) {
                return job.state == PoseJob::AT_WORK && job.model.boneMatrices == bone_matrices;
            });
        });
        show_ready();
    }
} // namespace

bool gfx_citro3d::show_finished_poses() {
    if (poses_open.load(std::memory_order_acquire) == 0) {
        return false;
    }
    std::scoped_lock lock(pose_mutex);
    show_ready();
    return poses_open.load(std::memory_order_acquire) != 0;
}

void gfx_citro3d::finish_poses() {
    if (poses_open.load(std::memory_order_acquire) == 0) {
        return;
    }
    std::unique_lock lock(pose_mutex);
    pose_finished.wait(lock, [] {
        return std::ranges::none_of(pose_jobs, [](const PoseJob& job) { return job.state == PoseJob::AT_WORK; });
    });
    show_ready();
}

// As raylib's UpdateModelAnimationBones and UpdateModelAnimationVertexBuffers: bone matrix = inverse(bind) * pose. The
// outline needs the normals.
void update_model_animation(Model model, ModelAnimation anim, float frame) {
    if (anim.keyframeCount <= 0 || !anim.keyframePoses || !model.skeleton.bones || !model.boneMatrices) {
        return;
    }
    // The baked poses hold every second frame (load_model_animations): blend between those two samples, so the
    // character moves at 60 frames a second like the engine's own frames, from half the memory.
    const int frames = anim.keyframeCount;
    const float within = std::fmod(std::max(frame, 0.0f), static_cast<float>(frames));
    const int sample = static_cast<int>(within * 0.5f);
    const float blend = std::clamp(within * 0.5f - static_cast<float>(sample), 0.0f, 1.0f);
    const int cur = std::min(sample * 2, frames - 1);
    int next = cur + 2;
    if (next > frames - 1) {
        next = cur < frames - 1 ? frames - 1 : 0; // the last frame, then back to the start as the engine loops
    }
    const Transform* a = anim.keyframePoses[cur];
    const Transform* b = anim.keyframePoses[next];
    if (!a || !b) {
        return;
    }
    std::vector<Mat4>* inverse_bind;
    {
        std::scoped_lock lock(anim_mutex);
        inverse_bind = &inverse_binds[model.boneMatrices];
    }
    if (inverse_bind->size() != model.skeleton.boneCount) {
        inverse_bind->resize(model.skeleton.boneCount);
        for (unsigned i = 0; i < model.skeleton.boneCount; ++i) {
            (*inverse_bind)[i] = matrix_invert(transform_matrix(model.skeleton.bindPose[i]));
        }
    }
    for (unsigned i = 0; i < model.skeleton.boneCount && i < anim.boneCount; i++) {
        Transform& pose = model.currentPose[i];
        pose.translation = v3_lerp(a[i].translation, b[i].translation, blend);
        pose.rotation = quat_slerp(a[i].rotation, b[i].rotation, blend);
        pose.scale = v3_lerp(a[i].scale, b[i].scale, blend);
        model.boneMatrices[i] = matrix_multiply((*inverse_bind)[i], transform_matrix(pose));
    }
    // The vertices are done on another core while this frame goes on; whoever needs the result waits for it
    // (finish_poses).
    finish_pose_of(model.boneMatrices);
    static thread_local Bones bones;
    bones.resize(model.skeleton.boneCount);
    for (unsigned i = 0; i < model.skeleton.boneCount; i++) {
        const Mat4& b = model.boneMatrices[i];
        bones[i] = {b.m0, b.m4, b.m8, b.m12, b.m1, b.m5, b.m9, b.m13, b.m2, b.m6, b.m10, b.m14};
    }
    PoseJob* job = take_pose_job();
    if (job) {
        job->bones.swap(bones);
        job->model = model;
        start_pose_job(*job);
    } else {
        static thread_local std::vector<gfx_citro3d::PosedMesh> posed;
        pose_vertices(model, bones, posed);
        for (const gfx_citro3d::PosedMesh& mesh : posed) {
            gfx_citro3d::show_mesh_pose(mesh);
        }
    }
}
#endif
