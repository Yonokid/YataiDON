#include <algorithm>

#include "internal.h"
#define CGLTF_IMPLEMENTATION
#include <cgltf.h>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <spdlog/spdlog.h>
#include <string>
#include <utility>

#include "math3d.h"

using namespace gfx_bgfx;

// ---- 3D -------------------------------------------------------------------------------
// Models load from glTF with cgltf; GPU and fallback CPU skinning share raylib 6.2's semantics.
// (rmodels.c LoadGLTF / LoadModelAnimationsGLTF / UpdateModelAnimation): material 0 is a
// default one, node world transforms are baked into the vertices, animations are sampled at 60 fps.

namespace {

    constexpr int MAX_MATERIAL_MAPS = 12; // raylib's, so any map_type indexes safely
    constexpr float GLTF_FRAMERATE = 60.0f;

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

    struct ChannelTrack {
        const cgltf_animation_channel* channel = nullptr;
        int key = 0; // where the last sample was found; sample times never decrease
    };

    // raylib GetPoseAtTimeGLTF, step and linear only
    template<int N>
    void sample_channel(ChannelTrack& track, float time, float* out) {
        const cgltf_animation_channel* ch = track.channel;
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
        for (int i = track.key; i + 1 < static_cast<int>(input->count); i++) {
            cgltf_accessor_read_float(input, i, &t0, 1);
            if (t0 > time) {
                break;
            }
            cgltf_accessor_read_float(input, i + 1, &t1, 1);
            if (time < t1) {
                key = track.key = i;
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

Model load_model(const char* path) {
    Model model;
    model.transform = mat4_identity();
    GltfFile file(path);
    const cgltf_data* data = file.data;
    if (!data) {
        return model;
    }

    int mesh_count = 0;
    for (size_t i = 0; i < data->nodes_count; i++) {
        if (const cgltf_mesh* mesh = data->nodes[i].mesh) {
            for (size_t p = 0; p < mesh->primitives_count; p++) {
                if (mesh->primitives[p].has_draco_mesh_compression) {
                    spdlog::warn("MODEL: [{}] Draco compression is not supported", path);
                    return model;
                }
                mesh_count += mesh->primitives[p].type == cgltf_primitive_type_triangles;
            }
        }
    }
    model.meshCount = mesh_count;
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
                mat.maps[material_map::DIFFUSE].texture = load_texture_from_image(img);
                if (src.extras.data && std::strstr(src.extras.data, "taikoEffectChangeColors")) {
                    retain_texture_pixels(mat.maps[material_map::DIFFUSE].texture, img);
                }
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
        upload_mesh(model.meshes[m]);
    }
    return model;
}

ModelAnimation* load_model_animations(const char* path, int* count) {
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
        ChannelTrack translate, rotate, scale;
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
                bc.translate.channel = &ch;
            } else if (ch.target_path == cgltf_animation_path_type_rotation) {
                bc.rotate.channel = &ch;
            } else if (ch.target_path == cgltf_animation_path_type_scale) {
                bc.scale.channel = &ch;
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
