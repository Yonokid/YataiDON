// Bakes a glTF animation file for the 3DS: every clip's poses at 60 frames a second, as the engine samples them
// (model_gltf.cpp's load_gltf_animations, the code gfx_bgfx/gltf.cpp uses), written flat so that the 3DS reads them in
// one piece. Built and run on the computer by stage_content.py:
//     bake_animations <in.glb> <out.c3anim>
// Format: "C3AN", version 2, clip count (u32 each); per clip name[32], frames (i32, at 60 a second), bones (u32);
// then every clip's samples: frames 0, 2, 4 ... and the last, each `bones` Transforms (10 floats) in skeleton order.
// Every second frame: the 3DS interpolates between them (half the memory; linear memory ran out in battle mode).
#define YATAIDON_HOST_BAKE
#include "../gfx/model_gltf.cpp"

// model_gltf.cpp's model loading is not used here; the renderer it would talk to is the 3DS's.
void gfx_citro3d::upload_mesh(Mesh&) {}
void gfx_citro3d::unload_mesh(Mesh&) {}
Texture load_texture_from_image(Image, bool) {
    return {};
}
void unload_texture(Texture) {}
Image load_image(const char*) {
    return {};
}
Image load_image_from_memory(std::span<const unsigned char>) {
    return {};
}
void retain_texture_pixels(Texture, Image) {}
void unload_image(Image) {}

int main(int argc, char** argv) {
    if (argc != 3) {
        std::fprintf(stderr, "usage: bake_animations <in.glb> <out.c3anim>\n");
        return 2;
    }
    int count = 0;
    ModelAnimation* anims = load_gltf_animations(argv[1], &count);
    if (!anims || count <= 0) {
        std::fprintf(stderr, "bake_animations: no animations in %s\n", argv[1]);
        return 1;
    }
    FILE* out = std::fopen(argv[2], "wb");
    if (!out) {
        return 1;
    }
    const uint32_t header[3] = {0x4E413343u /* "C3AN" */, 2u, static_cast<uint32_t>(count)};
    std::fwrite(header, sizeof(header), 1, out);
    for (int a = 0; a < count; a++) {
        char name[32] = {};
        std::snprintf(name, sizeof(name), "%s", anims[a].name);
        const int32_t frames = anims[a].keyframeCount;
        const uint32_t bones = anims[a].boneCount;
        std::fwrite(name, sizeof(name), 1, out);
        std::fwrite(&frames, sizeof(frames), 1, out);
        std::fwrite(&bones, sizeof(bones), 1, out);
    }
    size_t poses = 0;
    for (int a = 0; a < count; a++) {
        const int frames = anims[a].keyframeCount;
        for (int sample = 0; sample < (frames + 1) / 2 + (frames % 2 == 0 ? 1 : 0); sample++) {
            const int f = std::min(sample * 2, frames - 1);
            std::fwrite(anims[a].keyframePoses[f], sizeof(Transform), anims[a].boneCount, out);
            poses += anims[a].boneCount;
        }
    }
    std::fclose(out);
    static_assert(sizeof(Transform) == 40);
    std::printf("bake_animations: %d clips, %zu bone poses, %.1f MB\n", count, poses, poses * 40.0 / 1048576.0);
    return 0;
}
