#pragma once

#include <cstddef>
#include <cstdint>

struct Image;
struct Texture;

struct Mesh;

namespace gfx_citro3d {
    // In Image::mipmaps: a picture for the 3D character, stored as it is and repeating beyond its edges.
    inline constexpr int MODEL_PICTURE = 77;

    void upload_mesh(Mesh& mesh);
    void unload_mesh(Mesh& mesh);
    struct Vertex3D {
        float x, y, z;
        float u, v;
        // The normal (any length, at most 127 a side) and the outline's thickness here, 0 to 127 (the green channel of
        // the model's colours).
        signed char nx, ny, nz, thickness;
    };
    // begin gives the copy the GPU is not reading (null: no such mesh, or no memory), to be written on any thread;
    // written hands it to memory; show, on the main thread, has it drawn from then on.
    struct PosedMesh {
        unsigned id = 0;
        float lower[3], upper[3];
    };
    Vertex3D* begin_mesh_pose(unsigned id);
    void written_mesh_pose(unsigned id);
    void show_mesh_pose(const PosedMesh& mesh);
    // show_finished_poses: true if others are still in the making. finish_poses waits for those.
    bool show_finished_poses();
    void finish_poses();

    // What is drawn between the two is kept and shown again in the next frame: begin_part is then false, and there is
    // no end_part. Even and odd ids alternate. Only flat pictures and shapes on the top screen are kept.
    bool begin_part(unsigned id);
    // See platform_begin_moving_part.
    bool begin_moving_part(uint32_t what, float x, float y, float fade);
    void end_part();
    void label_rounded(float x, float y);
    void label_unfinished();

    // Skin pixels -> screen pixels, for the skin in use: 0.3125 for one of 1280x720. Its pictures are stored at this
    // scale; those it takes from a parent of another size at the parent's.
    float texture_scale();

    // Labels are built at twice the size they have on the screen and halved exactly when stored: glyphs then sit
    // on half pixels (a skin lines text up with runs of spaces 2.5 screen pixels wide) and outlines keep their
    // thickness.
    constexpr int TEXT_SUPERSAMPLE = 2;
    inline float text_scale() {
        return texture_scale() * TEXT_SUPERSAMPLE;
    }

    void read_page_now(const Texture& texture);

    // Uploads an image that was made at `scale` of its layout size (a label built at text_scale()): it is stored
    // at the screen's size and drawn on whole pixels; the texture reports the layout size.
    Texture load_prescaled(const Image& image, float scale);
    // Stored with at most `longest` pixels a side; drawn at its own size all the same.
    Texture load_within(const Image& image, int longest);

    // RGB565 in the GPU's tiles, flushed from the CPU's cache by the caller. Not to be written while the GPU may be
    // reading it. Id 0 without the memory.
    Texture make_live_picture(int width, int height, uint16_t*& texels);
    bool may_be_drawing(const Texture& texture);

    struct Counters {
        uint32_t batches = 0;
        // From the frame's vblank until its picture was complete; over 16.7 ms: a refresh late.
        float ready_ms = 0.0f;
    };

    void set_song_list_ahead(bool on);
    // The newest complete picture of the top screen, as the screen's memory holds it. Main thread; it stays as it is
    // until the frame is handed over.
    const void* top_picture();
    uint64_t close_seen();

    // Changed at the start of the next frame.
    void request_bottom_drum(bool drum);
    bool bottom_drum_requested();
    bool bottom_is_drum();
    // At once, for a fatal error after which no frame comes.
    void bottom_to_log_now();

} // namespace gfx_citro3d
