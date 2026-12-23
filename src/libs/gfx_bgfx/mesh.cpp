#include <algorithm>
#include <bx/math.h>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <spdlog/spdlog.h>
#include <thread>
#include <unordered_map>
#include <utility>

#include "../../platform/platform.h"
#include "../gfx/mesh_bounds.h"
#include "internal.h"
#include "math3d.h"

using namespace gfx_bgfx;

namespace {

    inline constexpr unsigned GPU_SKIN_BONES = 64;

    inline std::array<std::array<float, 4>, 3> skin_matrix_rows(const Mat4& matrix) {
        return {{{matrix.m0, matrix.m4, matrix.m8, matrix.m12},
                 {matrix.m1, matrix.m5, matrix.m9, matrix.m13},
                 {matrix.m2, matrix.m6, matrix.m10, matrix.m14}}};
    }

    class SkinningBounds {
        std::vector<MeshBounds> joints;
        float maximum_weight = 0;

    public:
        bool prepare(const Mesh& mesh) {
            joints.clear();
            maximum_weight = 0;
            if (!mesh.vertices || !mesh.boneIndices || !mesh.boneWeights || mesh.boneCount <= 0 ||
                mesh.boneCount > static_cast<int>(GPU_SKIN_BONES)) {
                return false;
            }
            joints.resize(mesh.boneCount);
            for (int vertex = 0; vertex < mesh.vertexCount; ++vertex) {
                const Vec3 point{mesh.vertices[vertex * 3], mesh.vertices[vertex * 3 + 1],
                                 mesh.vertices[vertex * 3 + 2]};
                float total = 0;
                for (int influence = 0; influence < 4; ++influence) {
                    const unsigned joint = mesh.boneIndices[vertex * 4 + influence];
                    const float weight = mesh.boneWeights[vertex * 4 + influence];
                    if (!std::isfinite(weight) || weight < 0) {
                        return false;
                    }
                    if (joint < joints.size() && weight > 0) {
                        joints[joint].include(point);
                        total += weight;
                    }
                }
                if (!std::isfinite(total)) {
                    return false;
                }
                maximum_weight = std::max(maximum_weight, total);
            }
            return maximum_weight > 0;
        }

        MeshBounds posed(std::span<const Mat4> matrices) const {
            MeshBounds result;
            result.include({0, 0, 0});
            for (size_t joint = 0; joint < joints.size() && joint < matrices.size(); ++joint) {
                if (joints[joint].valid) {
                    for (unsigned corner = 0; corner < 8; ++corner) {
                        result.include(vector3_transform(joints[joint].corner(corner), matrices[joint]));
                    }
                }
            }
            // A nonnegative weighted sum lies inside this box scaled by the largest weight sum.
            result.lower.x *= maximum_weight;
            result.lower.y *= maximum_weight;
            result.lower.z *= maximum_weight;
            result.upper.x *= maximum_weight;
            result.upper.y *= maximum_weight;
            result.upper.z *= maximum_weight;
            return result;
        }
    };

    struct CachedSkinPose {
        std::vector<Transform> pose;
        std::vector<Mat4> matrices;
        std::vector<std::array<float, 4>> position_rows, normal_rows;
        std::vector<MeshBounds> bounds;
    };

    class IntegerPoseCache {
        const void* animation = nullptr;
        size_t frame_count = 0, bone_count = 0, mesh_count = 0;
        std::vector<std::shared_ptr<const CachedSkinPose>> frames;

    public:
        static constexpr size_t budget = 4u << 20;

        bool select(const void* source, size_t count, size_t bones, size_t meshes) {
            const size_t bytes = bones * (sizeof(Transform) + sizeof(Mat4) + 6 * sizeof(std::array<float, 4>)) +
                                 meshes * sizeof(MeshBounds) + sizeof(CachedSkinPose) +
                                 sizeof(std::shared_ptr<const CachedSkinPose>) + 2 * sizeof(void*);
            if (animation != source || frame_count != count || bone_count != bones || mesh_count != meshes) {
                clear();
                animation = source;
                frame_count = count;
                bone_count = bones;
                mesh_count = meshes;
                if (source && count && bytes && count <= budget / bytes) {
                    frames.resize(count);
                }
            }
            return !frames.empty();
        }

        std::shared_ptr<const CachedSkinPose> get(size_t frame) const {
            return frame < frames.size() ? frames[frame] : nullptr;
        }

        void put(size_t frame, std::shared_ptr<const CachedSkinPose> pose) {
            if (frame < frames.size()) {
                frames[frame] = std::move(pose);
            }
        }

        void clear() {
            decltype(frames){}.swap(frames);
            animation = nullptr;
            frame_count = bone_count = mesh_count = 0;
        }
    };

    template<class T>
    class FrameKeepAlive {
        // bgfx uniform references must survive up to two frame calls with threaded rendering.
        std::array<std::vector<std::shared_ptr<const T>>, 3> frames;
        uint64_t frame = 0;

    public:
        uint64_t current_frame() const { return frame; }
        void keep(const std::shared_ptr<const T>& value) { frames[frame % frames.size()].push_back(value); }
        void advance() {
            ++frame;
            frames[frame % frames.size()].clear();
        }
        void clear() {
            for (auto& entries : frames) {
                entries.clear();
            }
            ++frame;
        }
    };

    FrameKeepAlive<CachedSkinPose> palette_frames;

    // raylib's vertex buffer indices for update_mesh_buffer
    constexpr int MESH_BUFFER_POSITION = 0, MESH_BUFFER_TEXCOORD = 1, MESH_BUFFER_NORMAL = 2, MESH_BUFFER_COLOR = 3;

    // ---- GPU meshes ----

    struct MeshVertex {
        float x, y, z, nx, ny, nz, u, v;
        uint32_t rgba;
    };

    struct SkinVertex {
        std::array<uint8_t, 4> joints;
        std::array<float, 4> weights;
    };
    static_assert(sizeof(SkinVertex) == 20);

    struct SkeletonCache;
    struct MeshSlot {
        bgfx::DynamicVertexBufferHandle vb = BGFX_INVALID_HANDLE;
        bgfx::IndexBufferHandle ib = BGFX_INVALID_HANDLE;
        bgfx::VertexBufferHandle skin = BGFX_INVALID_HANDLE;
        std::vector<MeshVertex> cpu; // what vb holds, patched by update_mesh_buffer
        SkinningBounds skin_bounds;
        MeshBounds posed_bounds;
        SkeletonCache* palette = nullptr;
        bool cpu_deformed = false;
    };

    bgfx::VertexLayout mesh_layout, skin_layout;
    std::vector<MeshSlot> mesh_slots; // id = index + 1 (Mesh::vaoId)
    struct SkeletonCache {
        std::vector<Mat4> inverse_bind;
        std::vector<Mat4> normals;
        std::vector<std::array<float, 4>> position_rows;
        std::vector<std::array<float, 4>> normal_rows;
        std::span<const Mat4> matrices;
        IntegerPoseCache poses;
        std::shared_ptr<const CachedSkinPose> active_pose;
        uint64_t retained_frame = UINT64_MAX;
        const CachedSkinPose* retained_pose = nullptr;
    };
    std::unordered_map<Mat4*, SkeletonCache> skeleton_caches;
    ProgramSlot mesh_program; // materials without a shader of their own
    bgfx::UniformHandle u_col_diffuse = BGFX_INVALID_HANDLE;
    bgfx::UniformHandle u_skin_position = BGFX_INVALID_HANDLE;
    bgfx::UniformHandle u_skin_normal = BGFX_INVALID_HANDLE;

    // 3D mode and raylib's face culling state (on, back faces, front = counter-clockwise)
    bool backface_culling = true;
    bool cull_front = false;

    MeshSlot* mesh_slot(unsigned id) {
        return id && id <= mesh_slots.size() && bgfx::isValid(mesh_slots[id - 1].vb) ? &mesh_slots[id - 1] : nullptr;
    }

} // namespace

namespace gfx_bgfx {

    void upload_mesh(Mesh& mesh) {
        if (mesh.vertexCount <= 0 || !mesh.vertices) {
            return;
        }
        MeshSlot slot;
        slot.cpu.resize(mesh.vertexCount);
        for (int i = 0; i < mesh.vertexCount; i++) {
            MeshVertex& v = slot.cpu[i];
            v.x = mesh.vertices[i * 3], v.y = mesh.vertices[i * 3 + 1], v.z = mesh.vertices[i * 3 + 2];
            if (mesh.normals) {
                v.nx = mesh.normals[i * 3], v.ny = mesh.normals[i * 3 + 1], v.nz = mesh.normals[i * 3 + 2];
            } else {
                v.nx = v.ny = v.nz = 0.0f;
            }
            if (mesh.texcoords) {
                v.u = mesh.texcoords[i * 2], v.v = mesh.texcoords[i * 2 + 1];
            } else {
                v.u = v.v = 0.0f;
            }
            v.rgba = mesh.colors ? static_cast<uint32_t>(mesh.colors[i * 4]) |
                                       static_cast<uint32_t>(mesh.colors[i * 4 + 1]) << 8 |
                                       static_cast<uint32_t>(mesh.colors[i * 4 + 2]) << 16 |
                                       static_cast<uint32_t>(mesh.colors[i * 4 + 3]) << 24
                                 : 0xffffffffu; // raylib's default for a missing colour attribute
        }
        slot.vb = bgfx::createDynamicVertexBuffer(
            bgfx::copy(slot.cpu.data(), static_cast<uint32_t>(slot.cpu.size() * sizeof(MeshVertex))), mesh_layout);
        if (caps->limits.maxVertexStreams >= 2 && caps->limits.maxVertexAttributes >= 6 &&
            bgfx::isValid(u_skin_position) && bgfx::isValid(u_skin_normal) && slot.skin_bounds.prepare(mesh)) {
            std::vector<SkinVertex> influences(mesh.vertexCount);
            for (int vertex = 0; vertex < mesh.vertexCount; ++vertex) {
                for (int influence = 0; influence < 4; ++influence) {
                    const auto joint = mesh.boneIndices[vertex * 4 + influence];
                    const bool valid = joint < mesh.boneCount;
                    influences[vertex].joints[influence] = valid ? joint : 0;
                    influences[vertex].weights[influence] = valid ? mesh.boneWeights[vertex * 4 + influence] : 0;
                }
            }
            slot.skin = bgfx::createVertexBuffer(
                bgfx::copy(influences.data(), static_cast<uint32_t>(influences.size() * sizeof(SkinVertex))),
                skin_layout);
        }
        if (mesh.indices) {
            slot.ib = bgfx::createIndexBuffer(
                bgfx::copy(mesh.indices, static_cast<uint32_t>(mesh.triangleCount * 3 * sizeof(unsigned short))));
        }
        mesh.vaoId = add_slot(mesh_slots, slot, [](const MeshSlot& s) { return bgfx::isValid(s.vb); });
    }

} // namespace gfx_bgfx

namespace {

    void destroy_mesh_slot(MeshSlot& slot) {
        destroy_handle(slot.vb);
        destroy_handle(slot.skin);
        destroy_handle(slot.ib);
        slot = {};
    }

    void unload_mesh(Mesh& mesh) {
        if (MeshSlot* slot = mesh_slot(mesh.vaoId)) {
            destroy_mesh_slot(*slot);
        }
        for (void* p : {reinterpret_cast<void*>(mesh.vertices), reinterpret_cast<void*>(mesh.texcoords),
                        reinterpret_cast<void*>(mesh.texcoords2), reinterpret_cast<void*>(mesh.normals),
                        reinterpret_cast<void*>(mesh.tangents), reinterpret_cast<void*>(mesh.colors),
                        reinterpret_cast<void*>(mesh.indices), reinterpret_cast<void*>(mesh.boneIndices),
                        reinterpret_cast<void*>(mesh.boneWeights), reinterpret_cast<void*>(mesh.animVertices),
                        reinterpret_cast<void*>(mesh.animNormals), reinterpret_cast<void*>(mesh.vboId)}) {
            std::free(p);
        }
    }

    // raylib's GL state as bgfx state: face culling, then y-flipped targets reverse the winding
    uint64_t cull_state() {
        if (!backface_culling) {
            return 0;
        }
        return (cull_front != pass.flip) ? BGFX_STATE_CULL_CCW : BGFX_STATE_CULL_CW;
    }

    void submit_mesh(const Mesh& mesh, const Material& material, const Mat4& transform, Color tint) {
        const MeshSlot* slot = mesh_slot(mesh.vaoId);
        if (!slot) {
            return;
        }
        flush();
        ProgramSlot& prog = is_shader_valid(material.shader) ? programs[material.shader.id] : mesh_program;
        const MaterialMap& diffuse = material.maps[material_map::DIFFUSE];
        const TextureSlot* tex = texture_slot(diffuse.texture.id);
        if (!tex) {
            tex = texture_slot(white_texture);
        }
        const Color c = diffuse.color;
        const float col[4] = {
            static_cast<float>(c.r * tint.r / 255) / 255.0f, static_cast<float>(c.g * tint.g / 255) / 255.0f,
            static_cast<float>(c.b * tint.b / 255) / 255.0f, static_cast<float>(c.a * tint.a / 255) / 255.0f};
        const auto model = to_bgfx(transform);
        bgfx::setTransform(model.data());
        bgfx::setVertexBuffer(0, slot->vb);
        const bool skinned = slot->palette && bgfx::isValid(slot->skin) && bgfx::isValid(prog.skinned);
        if (skinned) {
            bgfx::setVertexBuffer(1, slot->skin);
            auto& palette = *slot->palette;
            if (palette.active_pose) {
                if (palette.retained_frame != palette_frames.current_frame() ||
                    palette.retained_pose != palette.active_pose.get()) {
                    palette_frames.keep(palette.active_pose);
                    palette.retained_frame = palette_frames.current_frame();
                    palette.retained_pose = palette.active_pose.get();
                }
                const auto& pose = *palette.active_pose;
                const auto count = static_cast<uint16_t>(pose.position_rows.size());
                bgfx::setUniformRef(u_skin_position, pose.position_rows.data(), count);
                if (prog.skin_normals) {
                    bgfx::setUniformRef(u_skin_normal, pose.normal_rows.data(), count);
                }
            } else {
                const auto count = static_cast<uint16_t>(palette.position_rows.size());
                bgfx::setUniform(u_skin_position, palette.position_rows.data(), count);
                if (prog.skin_normals) {
                    bgfx::setUniform(u_skin_normal, palette.normal_rows.data(), count);
                }
            }
        }
        if (bgfx::isValid(slot->ib)) {
            bgfx::setIndexBuffer(slot->ib);
        }
        bgfx::setTexture(0, s_tex_color, tex->handle, sampler_flags(*tex));
        bgfx::setUniform(u_col_diffuse, col);
        const uint64_t depth = in_3d ? BGFX_STATE_WRITE_Z | BGFX_STATE_DEPTH_TEST_LEQUAL : 0;
        submit_draw(prog, skinned ? prog.skinned : prog.program, depth | cull_state());
    }

    class SkinWorker {
        std::mutex mutex;
        std::condition_variable ready, finished;
        std::function<void()> job;
        bool stopping = false;
        bool busy = false;
        std::thread thread;

    public:
        SkinWorker()
            : thread([this] {
                  platform_initialize_animation_worker();
                  std::unique_lock lock(mutex);
                  for (;;) {
                      ready.wait(lock, [this] { return stopping || busy; });
                      if (stopping) {
                          return;
                      }
                      lock.unlock();
                      job();
                      lock.lock();
                      job = {};
                      busy = false;
                      finished.notify_one();
                  }
              }) {}
        ~SkinWorker() {
            {
                std::scoped_lock lock(mutex);
                stopping = true;
            }
            ready.notify_one();
            thread.join();
        }
        void start(std::function<void()> work) {
            std::scoped_lock lock(mutex);
            job = std::move(work);
            busy = true;
            ready.notify_one();
        }
        void wait() {
            std::unique_lock lock(mutex);
            finished.wait(lock, [this] { return !busy; });
        }
    };

    // raylib UpdateModelAnimationVertexBuffers: CPU skinning into animVertices/animNormals
    void skin_meshes(Model& model, SkeletonCache& cache) {
        cache.matrices = {model.boneMatrices, model.skeleton.boneCount};
        auto& normal_mats = cache.normals;
        normal_mats.resize(model.skeleton.boneCount);
        cache.position_rows.resize(model.skeleton.boneCount * 3);
        cache.normal_rows.resize(model.skeleton.boneCount * 3);
        for (unsigned b = 0; b < model.skeleton.boneCount; b++) {
            normal_mats[b] = matrix_transpose(matrix_invert(model.boneMatrices[b]));
            const auto position = skin_matrix_rows(model.boneMatrices[b]);
            const auto normal = skin_matrix_rows(normal_mats[b]);
            std::ranges::copy(position, cache.position_rows.begin() + b * 3);
            std::ranges::copy(normal, cache.normal_rows.begin() + b * 3);
        }
        for (int m = 0; m < model.meshCount; m++) {
            Mesh& mesh = model.meshes[m];
            if (!mesh.boneWeights || !mesh.boneIndices) {
                continue;
            }
            MeshSlot* slot = mesh_slot(mesh.vaoId);
            const Material& material = model.materials[model.meshMaterial[m]];
            const ProgramSlot& program = is_shader_valid(material.shader) ? programs[material.shader.id] : mesh_program;
            if (slot && bgfx::isValid(slot->skin) && bgfx::isValid(program.skinned)) {
                if (slot->cpu_deformed) {
                    for (int vertex = 0; vertex < mesh.vertexCount; ++vertex) {
                        auto& v = slot->cpu[vertex];
                        v.x = mesh.vertices[vertex * 3];
                        v.y = mesh.vertices[vertex * 3 + 1];
                        v.z = mesh.vertices[vertex * 3 + 2];
                        if (mesh.normals) {
                            v.nx = mesh.normals[vertex * 3];
                            v.ny = mesh.normals[vertex * 3 + 1];
                            v.nz = mesh.normals[vertex * 3 + 2];
                        }
                    }
                    bgfx::update(
                        slot->vb, 0,
                        bgfx::copy(slot->cpu.data(), static_cast<uint32_t>(slot->cpu.size() * sizeof(MeshVertex))));
                    slot->cpu_deformed = false;
                }
                slot->palette = &cache;
                slot->posed_bounds = slot->skin_bounds.posed(cache.matrices);
                continue;
            }
            if (slot) {
                slot->palette = nullptr;
                slot->cpu_deformed = true;
            }
            const size_t floats = static_cast<size_t>(mesh.vertexCount) * 3;
            if (!mesh.animVertices) {
                mesh.animVertices = static_cast<float*>(std::malloc(floats * sizeof(float)));
            }
            if (mesh.normals && !mesh.animNormals) {
                mesh.animNormals = static_cast<float*>(std::malloc(floats * sizeof(float)));
            }
            bool changed = false;
            auto skin_range = [&](int begin, int end) {
                bool range_changed = false;
                for (int v = begin; v < end; v++) {
                    Vec3 pos{}, nrm{};
                    const Vec3 src{mesh.vertices[v * 3], mesh.vertices[v * 3 + 1], mesh.vertices[v * 3 + 2]};
                    const Vec3 src_n = mesh.normals
                                           ? Vec3{mesh.normals[v * 3], mesh.normals[v * 3 + 1], mesh.normals[v * 3 + 2]}
                                           : Vec3{};
                    for (int j = 0; j < 4; j++) {
                        const float w = mesh.boneWeights[v * 4 + j];
                        const unsigned b = mesh.boneIndices[v * 4 + j];
                        if (w == 0.0f || b >= model.skeleton.boneCount) {
                            continue;
                        }
                        pos = v3_add(pos, v3_scale(vector3_transform(src, model.boneMatrices[b]), w));
                        if (mesh.animNormals) {
                            nrm = v3_add(nrm, v3_scale(v3_transform_dir(src_n, normal_mats[b]), w));
                        }
                        range_changed = true;
                    }
                    mesh.animVertices[v * 3] = pos.x, mesh.animVertices[v * 3 + 1] = pos.y,
                                          mesh.animVertices[v * 3 + 2] = pos.z;
                    if (mesh.animNormals) {
                        mesh.animNormals[v * 3] = nrm.x, mesh.animNormals[v * 3 + 1] = nrm.y,
                                             mesh.animNormals[v * 3 + 2] = nrm.z;
                    }
                    if (slot && v < static_cast<int>(slot->cpu.size())) {
                        auto& vertex = slot->cpu[v];
                        vertex.x = pos.x;
                        vertex.y = pos.y;
                        vertex.z = pos.z;
                        if (mesh.animNormals) {
                            vertex.nx = nrm.x;
                            vertex.ny = nrm.y;
                            vertex.nz = nrm.z;
                        }
                    }
                }
                return range_changed;
            };
            if (platform_threaded_renderer() && mesh.vertexCount >= 2048) {
                static SkinWorker worker;
                bool worker_changed = false;
                const int middle = mesh.vertexCount / 2;
                worker.start([&] { worker_changed = skin_range(0, middle); });
                changed = skin_range(middle, mesh.vertexCount);
                worker.wait();
                changed = changed || worker_changed;
            } else {
                changed = skin_range(0, mesh.vertexCount);
            }
            if (changed && slot) {
                bgfx::update(
                    slot->vb, 0,
                    bgfx::copy(slot->cpu.data(), static_cast<uint32_t>(slot->cpu.size() * sizeof(MeshVertex))));
            }
        }
    }

} // namespace

namespace gfx_bgfx {

    void init_3d() {
        mesh_layout.begin()
            .add(bgfx::Attrib::Position, 3, bgfx::AttribType::Float)
            .add(bgfx::Attrib::Normal, 3, bgfx::AttribType::Float)
            .add(bgfx::Attrib::TexCoord0, 2, bgfx::AttribType::Float)
            .add(bgfx::Attrib::Color0, 4, bgfx::AttribType::Uint8, true)
            .end();
        skin_layout.begin()
            .add(bgfx::Attrib::Indices, 4, bgfx::AttribType::Uint8, false, true)
            .add(bgfx::Attrib::Weight, 4, bgfx::AttribType::Float)
            .end();
        mesh_program = make_default_mesh_program();
        u_col_diffuse = bgfx::createUniform("colDiffuse", bgfx::UniformType::Vec4);
        u_skin_position = bgfx::createUniform("u_skinPosition", bgfx::UniformType::Vec4, GPU_SKIN_BONES * 3);
        u_skin_normal = bgfx::createUniform("u_skinNormal", bgfx::UniformType::Vec4, GPU_SKIN_BONES * 3);
    }

    void shutdown_3d() {
        for (auto& m : mesh_slots) {
            destroy_mesh_slot(m);
        }
        mesh_slots.clear();
        destroy_program(mesh_program);
        destroy_handle(u_col_diffuse);
        destroy_handle(u_skin_position);
        destroy_handle(u_skin_normal);
        skeleton_caches.clear();
    }

    void advance_skin_frames() {
        palette_frames.advance();
    }

    void clear_skin_frames() {
        palette_frames.clear();
    }

} // namespace gfx_bgfx

void unload_model(Model model) {
    skeleton_caches.erase(model.boneMatrices);
    for (int i = 0; i < model.meshCount; i++) {
        unload_mesh(model.meshes[i]);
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

void unload_model_animations(ModelAnimation* anims, int count) {
    if (!anims) {
        return;
    }
    for (auto& [key, cache] : skeleton_caches) {
        cache.poses.clear();
    }
    for (int a = 0; a < count; a++) {
        for (int f = 0; f < anims[a].keyframeCount; f++) {
            std::free(anims[a].keyframePoses[f]);
        }
        std::free(anims[a].keyframePoses);
    }
    std::free(anims);
}

void update_model_animation(Model model, ModelAnimation anim, float frame) {
    if (anim.keyframeCount <= 0 || !anim.keyframePoses || !model.skeleton.bones || !model.boneMatrices) {
        return;
    }
    // raylib UpdateModelAnimationBones: blend two keyframes, bone matrix = inverse(bind) * pose
    int cur = static_cast<int>(frame), next = cur + 1;
    const float blend = std::clamp(frame - static_cast<float>(cur), 0.0f, 1.0f);
    cur %= anim.keyframeCount;
    next %= anim.keyframeCount;
    const Transform* a = anim.keyframePoses[cur];
    const Transform* b = anim.keyframePoses[next];
    if (!a || !b) {
        return;
    }
    auto& cache = skeleton_caches[model.boneMatrices];
    cache.active_pose.reset();
    bool cache_pose = blend == 0.0f && anim.boneCount >= model.skeleton.boneCount;
    if (cache_pose) {
        for (int m = 0; m < model.meshCount; ++m) {
            const auto& mesh = model.meshes[m];
            if (!mesh.boneIndices || !mesh.boneWeights) {
                continue;
            }
            const auto* slot = mesh_slot(mesh.vaoId);
            const auto& material = model.materials[model.meshMaterial[m]];
            const auto& program = is_shader_valid(material.shader) ? programs[material.shader.id] : mesh_program;
            if (!slot || slot->cpu_deformed || !bgfx::isValid(slot->skin) || !bgfx::isValid(program.skinned)) {
                cache.poses.clear();
                cache_pose = false;
                break;
            }
        }
    }
    cache_pose = cache_pose &&
                 cache.poses.select(anim.keyframePoses, anim.keyframeCount, model.skeleton.boneCount, model.meshCount);
    if (cache_pose) {
        if (auto cached = cache.poses.get(cur)) {
            std::ranges::copy(cached->pose, model.currentPose);
            std::ranges::copy(cached->matrices, model.boneMatrices);
            cache.active_pose = cached;
            cache.matrices = {model.boneMatrices, model.skeleton.boneCount};
            for (int m = 0; m < model.meshCount; ++m) {
                if (auto* slot = mesh_slot(model.meshes[m].vaoId); slot && cached->bounds[m].valid) {
                    slot->palette = &cache;
                    slot->posed_bounds = cached->bounds[m];
                }
            }
            return;
        }
    }
    if (cache.inverse_bind.size() != model.skeleton.boneCount) {
        cache.inverse_bind.resize(model.skeleton.boneCount);
        for (unsigned i = 0; i < model.skeleton.boneCount; ++i) {
            cache.inverse_bind[i] = matrix_invert(transform_matrix(model.skeleton.bindPose[i]));
        }
    }
    for (unsigned i = 0; i < model.skeleton.boneCount && i < anim.boneCount; i++) {
        Transform& pose = model.currentPose[i];
        pose.translation = v3_lerp(a[i].translation, b[i].translation, blend);
        pose.rotation = quat_slerp(a[i].rotation, b[i].rotation, blend);
        pose.scale = v3_lerp(a[i].scale, b[i].scale, blend);
        model.boneMatrices[i] = matrix_multiply(cache.inverse_bind[i], transform_matrix(pose));
    }
    skin_meshes(model, cache);
    if (cache_pose) {
        auto cached = std::make_shared<CachedSkinPose>();
        cached->pose.assign(model.currentPose, model.currentPose + model.skeleton.boneCount);
        cached->matrices.assign(model.boneMatrices, model.boneMatrices + model.skeleton.boneCount);
        cached->position_rows = cache.position_rows;
        cached->normal_rows = cache.normal_rows;
        cached->bounds.resize(model.meshCount);
        for (int m = 0; m < model.meshCount; ++m) {
            if (const auto* slot = mesh_slot(model.meshes[m].vaoId); slot && slot->palette) {
                cached->bounds[m] = slot->posed_bounds;
            }
        }
        cache.active_pose = cached;
        cache.poses.put(cur, std::move(cached));
    }
}

bool get_mesh_bounds(const Mesh& mesh, Vec3& lower, Vec3& upper) {
    if (const auto* slot = mesh_slot(mesh.vaoId); slot && slot->palette && slot->posed_bounds.valid) {
        lower = slot->posed_bounds.lower;
        upper = slot->posed_bounds.upper;
        return true;
    }
    return cpu_mesh_bounds(mesh, lower, upper);
}

void update_mesh_buffer(Mesh mesh, int index, const void* data, int data_size, int offset) {
    MeshSlot* slot = mesh_slot(mesh.vaoId);
    if (!slot || !data) {
        return;
    }
    if (index == MESH_BUFFER_COLOR) {
        const int first = offset / 4;
        const int n = std::min(data_size / 4, static_cast<int>(slot->cpu.size()) - first);
        if (n > 0) {
            for (int i = 0; i < n; i++) {
                std::memcpy(&slot->cpu[first + i].rgba, static_cast<const unsigned char*>(data) + i * 4, 4);
            }
            bgfx::update(slot->vb, static_cast<uint32_t>(first),
                         bgfx::copy(slot->cpu.data() + first, static_cast<uint32_t>(n * sizeof(MeshVertex))));
        }
        return;
    }
    const int comps = index == MESH_BUFFER_TEXCOORD ? 2 : 3;
    auto field = [&](MeshVertex& v) {
        return index == MESH_BUFFER_POSITION ? &v.x : index == MESH_BUFFER_NORMAL ? &v.nx : &v.u;
    };
    if (index != MESH_BUFFER_POSITION && index != MESH_BUFFER_NORMAL && index != MESH_BUFFER_TEXCOORD) {
        spdlog::warn("bgfx: update_mesh_buffer index {} not supported", index); // ponytail: colours never change
        return;
    }
    const int stride = comps * static_cast<int>(sizeof(float));
    const int first = offset / stride;
    const int n = std::min(data_size / stride, static_cast<int>(slot->cpu.size()) - first);
    const auto* src = static_cast<const float*>(data);
    for (int i = 0; i < n; i++) {
        std::memcpy(field(slot->cpu[first + i]), src + i * comps, stride);
    }
    if (n > 0) {
        if (slot->palette) {
            slot->palette->poses.clear();
        }
        if (index == MESH_BUFFER_POSITION && bgfx::isValid(slot->skin)) {
            slot->skin_bounds.prepare(mesh);
            if (slot->palette) {
                slot->posed_bounds = slot->skin_bounds.posed(slot->palette->matrices);
            }
        }
        bgfx::update(slot->vb, static_cast<uint32_t>(first),
                     bgfx::copy(slot->cpu.data() + first, static_cast<uint32_t>(n * sizeof(MeshVertex))));
    }
}

void set_material_texture(Material* material, int map_type, Texture texture) {
    material->maps[map_type].texture = texture;
}

void draw_mesh(Mesh mesh, Material material, Mat4 transform) {
    submit_mesh(mesh, material, transform, Color::WHITE);
}

void draw_model(Model model, Vec3 pos, float scale, Color tint) {
    // raylib DrawModelEx without rotation: model.transform, then scale, then translation
    const Mat4 transform = matrix_multiply(
        model.transform, matrix_multiply(matrix_scale(scale, scale, scale), matrix_translate(pos.x, pos.y, pos.z)));
    for (int i = 0; i < model.meshCount; i++) {
        submit_mesh(model.meshes[i], model.materials[model.meshMaterial[i]], transform, tint);
    }
}

void begin_mode_3d(Camera3D camera) {
    open_pass(pass.target); // a view of its own for the camera's transforms
    in_3d = true;
    // raylib BeginMode3D: right-handed, near/far 0.05/4000, aspect of the current target
    constexpr float near = 0.05f, far = 4000.0f;
    const float aspect = static_cast<float>(pass.width) / static_cast<float>(std::max(pass.height, 1));
    float view[16], proj[16];
    bx::mtxLookAt(view, {camera.position.x, camera.position.y, camera.position.z},
                  {camera.target.x, camera.target.y, camera.target.z}, {camera.up.x, camera.up.y, camera.up.z},
                  bx::Handedness::Right);
    if (camera.projection == camera_projection::ORTHOGRAPHIC) {
        const float top = camera.fovy / 2.0f, right = top * aspect;
        bx::mtxOrtho(proj, -right, right, -top, top, near, far, 0.0f, caps->homogeneousDepth, bx::Handedness::Right);
    } else {
        bx::mtxProj(proj, camera.fovy, aspect, near, far, caps->homogeneousDepth, bx::Handedness::Right);
    }
    if (pass.flip) { // render targets are stored bottom-up, as in GL
        for (int i : {1, 5, 9, 13}) {
            proj[i] = -proj[i];
        }
    }
    bgfx::setViewTransform(pass.view, view, proj);
}

void end_mode_3d() {
    in_3d = false;
    open_pass(pass.target);
}

void set_backface_culling(bool enabled) {
    backface_culling = enabled;
}

void set_cull_face(int face) {
    cull_front = face == cull_face::FRONT;
}
