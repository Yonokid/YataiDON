#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

// Services every platform provides. CMake compiles exactly one platform's sources,
// so callers include this header and call these without platform guards.

// What a platform does differently, fixed for the whole run. The defaults are for a computer.
struct PlatformTraits {
    // Bytes of decoded images a screen load may hold.
    size_t image_prefetch_budget = size_t{128} << 20;
    // Bytes of label pixels to keep; past it, labels not drawn for a while are dropped and rebuilt. 0: no limit.
    size_t label_budget = 0;
    // The most boxes an online battle may put on the wheel. 0: no limit.
    size_t most_match_boxes = 0;
    // Every how many frames the play screen's background is animated. Above 1 its script updates on one frame and
    // draws into a picture on the next, and every frame shows that picture.
    int background_interval = 1;
    // Sounds at least this long are streamed from disk instead of decoded into memory (0: never).
    float sound_stream_seconds = 0.0f;
    // Shown when song select meets songs the last scan did not see. Empty: nothing.
    std::string_view new_songs_hint;
    // Bytes of folder covers and icons, at the size of their files, to load with song select and keep while it lasts.
    // The rest, and all of them where this is 0, load when their box comes on screen.
    size_t folder_picture_budget = 0;
    bool song_preview_images = true;
    // Whether load_texture_from_image and platform_load_text_texture may run on any thread.
    bool textures_off_main_thread = false;
    // Keep the undownloaded charts of an online collection in one file, which platform_read_file reads them from.
    bool keeps_online_charts_together = false;
    // Song files are then not looked for on every lookup.
    bool only_game_removes_songs = false;
    // False: only the song being previewed or played is measured.
    bool measure_loudness_ahead = true;
    bool save_scores_in_background = false;
    // False: videos, storyboards and their sounds stay in the .osz, which is then kept.
    bool unpacks_whole_beatmaps = true;
    // Animations are then shared, not copied; update_model_animation must leave bones beyond the animation's at rest.
    bool borrow_animation_poses = false;
    // The touch drum is then not drawn over the game's screen when the second screen is not showing it.
    bool drum_only_on_second_screen = false;
    // Whether a texture a script asks for again and again is the same Lua object while that one is in use.
    bool reuses_lua_textures = false;
};
const PlatformTraits& platform_traits();

// Prepares the directory the game runs from (assets, config, scores) and returns it.
// An empty path keeps the current working directory.
std::filesystem::path platform_get_working_directory();

// Installs signal/exception handlers that report the crash before exiting.
void platform_install_crash_handlers();

// Destroys the main window, working around platform driver teardown issues.
void platform_close_window();

// Runs once the window exists (e.g. hooking mobile app lifecycle events).
void platform_initialize_after_window();

// Polls native input on the main thread before SDL events are published.
void platform_poll_input();

// Called just before the input buffers are cleared after a load: a platform that queues presses drops them here. What
// is still held then counts as held, not as a new press.
void platform_collect_input();

// Gives a persistent animation worker a platform-appropriate scheduling preference.
void platform_initialize_animation_worker();

// Monotonic milliseconds since an arbitrary epoch, frozen while the app is
// suspended (backgrounded on iOS/Android). Safe to call from any thread.
double platform_game_time_ms();

// True while the OS has the app backgrounded; frames should be skipped.
bool platform_is_suspended();

// Runs the game's main; a platform can wrap it to report errors that escape it.
int platform_run_main(int (*game_main)(int, char**), int argc, char** argv);

// Adjusts the window flags (gfx.h window_flag) before the window is created.
unsigned platform_window_flags(unsigned flags);

// Supersampling factor for offscreen 3D character rendering before its FXAA pass
// (2 on most platforms; 1 where the GPU has no headroom at native resolution).
float platform_supersample();

// How many files to download at once. Lower where the network stack serves few sockets at a time.
int platform_download_connections();

// Creates the main window.
void platform_init_window();

// Requests a target frame rate (-1 = unlimited) and returns the one in effect,
// e.g. the output refresh a console display actually switched to.
int platform_apply_target_fps(int fps);

bool platform_present_paces_frames();

// True where frames follow the display even with video.vsync off.
bool platform_always_vsynced();

// Texture uploads are split into chunk_bytes pieces and flushed to the GPU once flush_bytes are
// queued. flush_after_draws also flushes after the frame has draws, dropping that frame.
struct TextureUploadBudget {
    size_t chunk_bytes;
    size_t flush_bytes;
    bool flush_after_draws;
};
TextureUploadBudget platform_texture_upload_budget();
bool platform_threaded_renderer();

// A platform's own audio output, used in place of SDL/RtAudio where it has one. The mix
// callback fills `frames` interleaved stereo floats. Returns null when the platform has none;
// on success `sample_rate` and `frames` hold what the device actually runs at.
struct PlatformAudioDevice;
using PlatformMixCallback = void (*)(float* out, unsigned int frames, void* context);
PlatformAudioDevice* platform_open_audio(PlatformMixCallback mix, void* context, double& sample_rate,
                                         unsigned long& frames);
void platform_close_audio(PlatformAudioDevice* device);

// A platform's hardware video decoder. next() fills the next RGBA frame (false at the end)
// and throws on failure, after which the caller continues in software.
class PlatformVideoDecoder {
public:
    virtual ~PlatformVideoDecoder() = default;
    virtual bool next(std::vector<uint8_t>& rgba, int& width, int& height) = 0;
};
// Null when the platform has none or cannot decode `path`: the software decoder is used.
std::unique_ptr<PlatformVideoDecoder> platform_open_video_decoder(const std::filesystem::path& path,
                                                                  const std::atomic<bool>& stop);

// True once after a native on-screen keyboard dialog returned its finished text: the edited
// field is replaced rather than appended to.
bool platform_take_text_replacement();

// False where a screen full of per-label worker threads exceeds native resources.
bool platform_async_text_build();

// Scale at which text labels are rasterised. The sizes they report stay in layout pixels.
float platform_text_raster_scale();
// Uploads a label built at that scale. The texture's width and height are the image's divided by the scale.
struct Image;
struct Texture;
Texture platform_load_text_texture(const Image& image, float raster_scale);

// A folder's cover or icon in song select.
Texture platform_load_folder_picture(const std::filesystem::path& file);

// Adjusts a label's own copy of its font. Called with layout sizes where the raster scale is not 1; `ttf` is the font
// file.
struct Font;
void platform_adjust_label_font(Font& font, std::span<const unsigned char> ttf, float layout_font_size,
                                float layout_spacing);

// Supplies a cache timestamp and size without repeated portable filesystem queries.
bool platform_file_stamp(const std::filesystem::path& path, int64_t& mtime, int64_t& size);

struct PlatformFileEntry {
    std::filesystem::path path;
    bool directory;
    int64_t size;
};
// Discards native metadata from a previous chart scan before the next walk.
void platform_begin_file_scan();
// Entries have no symlinks. False leaves traversal to the portable implementation.
bool platform_list_directory(const std::filesystem::path& path, std::vector<PlatformFileEntry>& entries);

// Reads a whole file through a faster native path where the platform has one; false means
// "no native path", and the caller uses the portable reader.
bool platform_read_file(const char* path, std::vector<unsigned char>& out);

// Forces a closed file's contents to disk. Call it before renaming the file over one that matters:
// a power cut can otherwise keep the rename and lose the data, leaving an empty file.
bool platform_sync_file(const std::filesystem::path& path);

// Resolves native device paths that the portable filesystem cannot canonicalize.
// False keeps portable symlink resolution in the caller.
bool platform_resolve_file_path(const std::filesystem::path& path, std::filesystem::path& resolved);

// Whether the settings screen offers an option (empty value) or one of its values,
// e.g. no window-mode options on a console.
bool platform_offers_setting(std::string_view path, std::string_view value);

// True where streaming a song preview from disk would stall the UI (slow storage): previews
// are decoded whole on a worker thread instead.
bool platform_preload_song_previews();

// SCAN: walk the song folders and check every chart. TRUST: take the cached list as it is; new songs show after a later
// scan. RESCAN: scan, where TRUST is the usual answer.
enum class SongCacheUse {
    SCAN,
    TRUST,
    RESCAN
};
SongCacheUse platform_song_cache_use();

// Small background cache writes wait while true. Any thread.
bool platform_hold_background_writes();

// Long background computations pause while true. Any thread.
bool platform_hold_background_work();

// A song box was selected and its preview may be opened in a moment.
void platform_prepare_song_preview(const std::filesystem::path& wave);
// The song box leaves `wave` alone until this is true.
bool platform_song_preview_ready(const std::filesystem::path& wave);

// The calling thread starts (true) or ends (false) work the player is waiting for.
void platform_player_waits_for_this_thread(bool waits);
// The calling thread does long work nobody waits for: a platform may put it behind the others (a no-op elsewhere).
void platform_background_thread();

// While true, a thread the system has no room for is refused at once instead of waited for.
void platform_new_threads_are_optional(bool optional);

class OptionalThreads {
public:
    OptionalThreads() { platform_new_threads_are_optional(true); }
    ~OptionalThreads() { platform_new_threads_are_optional(false); }
    OptionalThreads(const OptionalThreads&) = delete;
    OptionalThreads& operator=(const OptionalThreads&) = delete;
};

class PlayerWaitsForThisThread {
public:
    explicit PlayerWaitsForThisThread(bool waits = true) : waits(waits) {
        if (waits) {
            platform_player_waits_for_this_thread(true);
        }
    }
    ~PlayerWaitsForThisThread() {
        if (waits) {
            platform_player_waits_for_this_thread(false);
        }
    }
    PlayerWaitsForThisThread(const PlayerWaitsForThisThread&) = delete;
    PlayerWaitsForThisThread& operator=(const PlayerWaitsForThisThread&) = delete;

private:
    bool waits;
};

// Lets the platform sound a live drum the moment a press arrives. The game names the two sounds once a frame;
// platform_drum_sound_started is then true once per press, and the game does not play the sound itself.
enum class PlayerNum;
void platform_drum_live(PlayerNum input_player, PlayerNum sound_player, const std::string& don, const std::string& kat);
bool platform_drum_sound_started(PlayerNum sound_player, bool don);
// The same for a drum the game plays itself (auto play, a replay). False: the caller plays the sound.
void platform_drum_ready(PlayerNum sound_player, const std::string& don, const std::string& kat);
bool platform_drum_hit(PlayerNum sound_player, bool don);
// How much later a song is heard than the mixer's position says, beyond the delay of the drum sounds above.
double platform_song_lag_ms();

// Around a costly drawing that may run at half the frame rate. False: last frame's was shown again; draw nothing and do
// not call platform_end_part. Even and odd `part`s take turns.
bool platform_begin_part(unsigned part);
// The same for a drawing that only moves and fades as a whole. `what` is unique to the drawing, not 0, and has to
// change when anything but place and fade does.
bool platform_begin_moving_part(uint32_t what, float x, float y, float fade);
void platform_end_part();
// Named just before a label whose place was rounded to whole skin pixels: the place before that.
void platform_label_rounded(float x, float y);
// Called when a label is drawn that had no picture yet. It is missing from the drawing, or was placed by a size that
// was only now found, so that the next drawing differs.
void platform_label_unfinished();

// False: a newer pose is still being made, so the picture has to be drawn once more after this one.
bool platform_character_pose_complete();
// Called before a model's own vertices are changed: returns when no pose is being made from them.
void platform_finish_character_poses();

// True when memory allows keeping decoded/uploaded skin assets after a screen unloads
// (see asset_cache.h), so revisiting a screen skips disk reads and decoding.
bool platform_retains_assets();

// Reads a picture now that would otherwise wait for its first draw.
void platform_read_texture_now(const Texture& texture);

size_t platform_sound_cache_bytes();

// Seconds to add to the system clock for UTC, which the online server wants. 0 unless the system clock holds local time
// and knows no time zone.
int64_t platform_clock_to_utc();

// Applies allocator settings that keep large transient buffers from fragmenting the heap.
void platform_configure_allocator();

// Returns free allocator pages to the OS where the platform's allocator supports it.
void platform_trim_heap();

// True where the OS has no back gesture or button of its own (iOS): a touch back button is drawn top right.
bool platform_touch_back_button();

std::optional<std::filesystem::path> platform_replay_file();

void* platform_second_screen(int& w, int& h);

bool platform_hold_second_screen(void* window);

// The drum buttons a player's controller has on the current screen, where the platform has its own; null for those in
// the settings. `player` is P1 or P2.
struct DrumBindings;
const DrumBindings* platform_pad_bindings(PlayerNum player);

struct lua_State;
struct DrawTextureParams;
// `index` has to be positive. False: the caller reads them itself.
bool platform_read_draw_params(lua_State* state, int index, DrawTextureParams& params);
struct LuaField {
    enum class Type : uint8_t {
        BOOLEAN,
        INTEGER,
        NUMBER
    };
    const char* name;
    Type type;
    union {
        bool boolean;
        int integer;
        double number;
    };
    LuaField(const char* name, bool value) : name(name), type(Type::BOOLEAN), boolean(value) {}
    LuaField(const char* name, int value) : name(name), type(Type::INTEGER), integer(value) {}
    LuaField(const char* name, double value) : name(name), type(Type::NUMBER), number(value) {}
};
// Pushes a new table. `kind` is an address of the caller's own, the same for the same names. False: nothing was pushed.
bool platform_push_lua_record(lua_State* state, const void* kind, std::span<const LuaField> fields);

// Seeds platform-specific defaults before reading ordinary config fields.
struct Config;
void platform_config_defaults(Config& config);

class PlatformCamera {
public:
    virtual ~PlatformCamera() = default;
    // Once a frame, main thread, without waiting. Null until the first picture is there.
    virtual const Texture* update() = 0;
};
// Null when the platform has none or cannot open it: SDL's camera is used.
std::unique_ptr<PlatformCamera> platform_open_camera();
