#pragma once

#include "../file/scores.h"

#if defined(NETWORK_URL) && defined(NETWORK_AUTH_KEY)
#define NETWORK_ENABLED 1
#ifdef _WIN32
#define CloseWindow CloseWindow_WinAPI
#define ShowCursor ShowCursor_WinAPI
#endif
#include <cpr/cpr.h>
#include <rapidjson/document.h>
#ifdef _WIN32
#undef CloseWindow
#undef ShowCursor
#undef GetObject // renames rapidjson's GetObject() to GetObjectA in every file including this
#endif
#endif

#include <array>
#include <atomic>
#include <future>
#include <map>
#include <memory>
#include <optional>
#include <rapidjson/document.h>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "../gfx/color_utils.h"
#include "../judge.h"

struct RemoteScore {
    std::string hash;
    int difficulty;
    Score score;
};

// best of every attempt at one dan course
struct RemoteDan {
    std::string course_id;
    std::string title;
    int dan_index = -1;
    int odai_result = 0;
    int score = 0;
    int arrival = 0;
};

struct RankingEntry {
    std::string username;
    int score = 0;
    int crown = 0;
};

struct RemoteUser {
    std::optional<std::string> username;
    std::optional<std::string> title;
    std::optional<int> title_bg;
    std::optional<int> player_board;
    std::optional<int> dan;
    bool gold = false;
    bool rainbow = false;
    std::vector<RemoteDan> dan_clears;
    int don_medals = -1; // -1 = the server did not send it
    int medals_max = 0;
    std::optional<std::array<Color, 3>> chara_colors;
    struct Costume {
        int head_index, body_index, cos_index;
        bool is_costume;
    };
    std::optional<Costume> costume;
    std::optional<int> acce_index;
    std::optional<int> paint_index;
    std::map<std::string, std::string> settings;
    std::vector<std::string> favorites;
    std::vector<std::string> recent;
    bool import_requested = false;
};

struct ReplayData {
    bool ok = false;
    std::string hash;
    int difficulty = 0;
    std::vector<std::pair<double, int>> input_log;
    PlayerData player_data;
};

struct GachaResult {
    int puchichara = -1;
    std::string error;
};

struct KinotakeSeat {
    int team = -1;
    int plays = 0;
    int64_t base = 0;  // scores
    int64_t total = 0; // with bonuses
    int64_t mine = 0;  // the player's all-time points (after the last play)
    int assist = 1;    // highest costume rate seen
    bool duet = false;
};
// Kinotake costumes (cos index): wearing one doubles the play's points. The package scan's, then the team's ちびどん.
// Returns the team the costume belongs to, -1 for none.
constexpr int kinotake_costume_team(int cos_index) {
    return cos_index == 101 || cos_index == 105 ? 0 : cos_index == 102 || cos_index == 106 ? 1 : -1;
}

struct KinotakeTally {
    KinotakeSeat seat[2];
    int64_t kinoko = 0, takenoko = 0; // today's team totals after the last answered play
    bool any() const { return seat[0].plays > 0 || seat[1].plays > 0; }
};

struct DonPresent {
    int type = -1; // 0 music, 1 tone, 2 dress, 3 head, 4 body
    int id = -1;
    int next_aim = -1; // -1 = the track has ended
};
struct DonTitle {
    std::string name;
    int points = 0;
};
struct DonSong {
    std::string title;
    int points = 0;
};
struct DonSeat {
    bool answered = false;
    std::vector<DonSong> songs; // in answer order
    std::vector<DonTitle> titles;
    int current = 0; // meter before the first answer since the last reset
    int aim = -1;
    std::vector<DonPresent> presents;
};

struct MedalSeat {
    bool answered = false;
    int now = 0; // balance before the first claim since the last reset
    int add = 0; // every claim since then
    int max = 0;
    bool daily = false, weekly = false, monthly = false;
    int submitted = 0; // claims sent since the last reset
    int resolved = 0;  // claims answered or failed since then
    int last_ok = 0;   // the `resolved` count of the latest answered claim
    int last_add = 0;
    bool last_daily = false, last_weekly = false, last_monthly = false;
};
struct AIBattleBest {
    int good = 0;
    int ok = 0;
    int bad = 0;
    int drumroll = 0;
};
struct AIBattleProgress {
    bool answered = false;
    int rank_before = 0;
    int rank_after = 0;
    int tokens_before = 0;
    int tokens_after = 0;
    int next_rank_tokens = -1;       // -1 once the rank can't rise
    int next_rank_after_tokens = -1; // the same for rank_after
    int wins_before = 0;
    int wins_after = 0;
    bool fulfilled = false;
    bool first = false;
    bool challenge = false;
    int next_reward_wins = -1; // -1 once every reward is earned
    std::string next_reward_name;
    std::string reward_kind; // "song", "head", "body", "title"; empty = this win gave no reward
    std::string reward_name;
    bool all_rewards = false;
    std::vector<AIBattleBest> bests;
};
struct AIBattleStatus {
    bool answered = false;
    int rank = 0;
    int tokens = 0;
    int next_rank_tokens = -1;
    int wins = 0;
    int next_reward_wins = -1;
};
struct BattleBoss {
    int hp = 0;
    int max = 0;
};
struct BattleStatus {
    bool answered = false;
    int bond = 1;
    int exp = 0;
    int exp_next = -1; // -1 at the max bond level
    int best_power = 0;
    int stones = 0;
    int moves = 1;
    int move_cost = -1;               // stones the next move asks for; -1 once all are unlocked
    int stage = 1;                    // the furthest open stage
    int cleared = 0;                  // bit n: stage n's boss beaten
    std::vector<int> skills;          // the skill picker's slots
    int orbs = 0;                     // Maou event: mysterious orbs toward the next orb reward
    int orb_rewards = 0;              // 1: Hacchake Fire unlocked, 2: the EX stage is open
    int orb_cost = -1;                // orbs the next orb reward asks for; -1 while white chests can't drop
    std::vector<std::string> story;   // story scene ids due, in play order
    std::map<int, BattleBoss> bosses; // by stage
};
struct BattleProgress {
    bool answered = false;
    BattleStatus before;
    BattleStatus after;
    std::optional<BattleBoss> boss_before; // set on boss stages
    int boss_hp_after = 0;
    std::vector<int> chests;     // stones in each
    std::vector<int> orb_chests; // orbs in each white chest
    std::string reward_kind;     // "song", "costume" or "title" on a boss's first defeat, else empty
    std::string reward_name;
    std::string orb_reward_kind; // "move" or "song" when the orbs paid for one, else empty
    std::string orb_reward_name;
};
struct ShopGood {
    int type = -1; // 2 dress, 3 head, 4 body, 5 puchichara, 6 title
    int id = -1;
    int cost = 0;
    bool owned = false;
    std::string name; // titles only: the skin has no names for them
};
struct ShopSeat {
    bool answered = false;
    int medals = 0;
    int max = 0;
    std::vector<ShopGood> goods;
};
struct ShopBuyResult {
    int seat = 0;
    std::string status; // ok, already, shortage, lineup or error
    int medals = 0;
};

struct Outfit {
    int slot = 0;
    std::string name;
    int head_index = 0;
    int body_index = 0;
    int cos_index = 0;
    bool is_costume = true;
    int paint_index = 0;
};

struct OwnedCosmetics {
    bool all = true;
    bool account = false; // read from the server; false for guests and offline
    std::set<int> costume;
    std::set<int> head;
    std::set<int> body;
    std::vector<Outfit> outfits;
};

std::string modifiers_to_json(const Modifiers& modifiers);

class NetworkClient {
public:
    void update(double current_ms);

    bool is_online() const { return online; }
    bool is_outdated() const { return outdated; }
    bool is_tournament() const { return online && tournament; }
    bool tournament_offline() const { return !online && tournament; }

    std::vector<std::string> active_campaigns() const;
    const std::string& news() const { return news_; }

    std::string register_user(const std::string& username, const std::string& idm = "");
    std::string map_to_json(const InputLog& log);
    void submit_score(const std::string& hash, int difficulty, const std::string& access_code, const Score& score,
                      const InputLog& input_log, int64_t played_at, const std::string& modifiers_json,
                      bool chara_is_costume, int chara_cos_index, const std::string& source_folder = "", int gauge = -1,
                      const std::optional<JudgeParams>& judge_params = std::nullopt);
    void submit_dan(const std::string& access_code, const std::string& course_id, const DanResultData& rd, int arrival);

    bool check_import_requested(const std::string& access_code);
    bool import_scores(const std::string& access_code, const std::string& scores_json);

    bool fetch_chara_colors(const std::string& access_code, Color& color_1, Color& color_2, Color& color_3);

    bool fetch_username(const std::string& access_code, std::string& username);
    void update_username(const std::string& access_code, const std::string& username);

    void update_settings(const std::string& access_code, const std::string& key, const std::string& value);

    void push_modifiers(const std::string& access_code, const PlayerData& player);
    void update_song_list(const std::string& access_code, const std::string& kind,
                          const std::vector<std::string>& hashes);

    bool fetch_title(const std::string& access_code, std::string& title);
    bool fetch_title_bg(const std::string& access_code, int& title_bg);

    bool fetch_costume(const std::string& access_code, int& head_index, int& body_index, int& cos_index,
                       bool& is_costume);

    // One GET /user for the whole profile. Blocking; safe to call from a worker thread
    std::optional<RemoteUser> fetch_user(const std::string& access_code);

    bool probe_online();
    // Non-blocking probe_online: sends a heartbeat now; is_online() updates when it lands
    void start_probe();
    bool probing() const { return probing_; }
    void update_costume(const std::string& access_code, int head_index, int body_index, int cos_index, bool is_costume);
    void apply_outfit(const std::string& access_code, int slot);

    // One GET /poll_jump fills both the song and replay jump results
    void poll_jump(const std::string& access_code);
    std::optional<std::string> take_song_jump_result();
    std::optional<int> take_replay_jump_result();

    std::vector<RemoteScore> fetch_scores(const std::string& access_code);
    void request_replay(int score_id);
    std::optional<ReplayData> take_replay_result();

    std::optional<std::vector<RankingEntry>> song_leaderboard(const std::string& hash);

    int popular_rank(const std::string& hash);
    struct PopularSong {
        std::string title;
        std::string genre;
    };
    const std::vector<PopularSong>* popular_songs();
    // Hiroba's player leaderboard (by rating) and newest songs; nullptr until the first request answers
    struct TopPlayer {
        std::string name;
        double rating = 0;
    };
    const std::vector<TopPlayer>* top_players();
    const std::vector<PopularSong>* new_songs();

    void spin_gacha(const std::string& access_code);
    std::optional<GachaResult> take_gacha_result();

    void submit_kinotake(int seat, const std::string& access_code, int team, int score, bool duet, bool costume);
    bool kinotake_pending() const { return kinotake_pending_count_ > 0; }
    const KinotakeTally& kinotake_tally() const { return kinotake_tally_; }
    void reset_kinotake_tally() { kinotake_tally_ = {}; }
    void submit_don_points(int seat, const std::string& access_code, int gauge, const std::string& title);
    bool don_points_pending() const {
#if defined(NETWORK_ENABLED)
        return !pending_don_points.empty();
#else
        return false;
#endif
    }
    const DonSeat& don_seat(int seat) const { return don_seats[seat]; }
    void reset_don_points() { don_seats[0] = {}, don_seats[1] = {}; }
    void submit_medals(int seat, const std::string& access_code, bool online_battle);
    void submit_revive_result(const std::string& access_code, bool success);
    const MedalSeat& medal_seat(int seat) const { return medal_seats[seat]; }
    void reset_medals() { medal_seats[0] = {}, medal_seats[1] = {}; }
    void request_reward_shop(int seat, const std::string& access_code);
    const ShopSeat& shop_seat(int seat) const { return shop_seats[seat]; }
    void buy_shop_good(int seat, const std::string& access_code, int type, int id);
    std::optional<ShopBuyResult> take_shop_buy_result();
    // Medal claims and lineup fetches still in flight
    bool reward_shop_pending() const { return reward_shop_pending_count_ > 0; }
    OwnedCosmetics fetch_owned_cosmetics(const std::string& access_code);
    void unlock_campaign_costume(const std::string& access_code, int cos_index);
    int kinotake_leader() const { return kinotake_leader_; }

    void submit_ai_battle(const std::string& access_code, const std::string& song_hash, int difficulty, int stars,
                          bool won, bool assigned, const std::string& sections);
    AIBattleStatus fetch_ai_battle_status(const std::string& access_code);
    bool ai_battle_pending() const {
#if defined(NETWORK_ENABLED)
        return !pending_ai_battle.empty();
#else
        return false;
#endif
    }
    const AIBattleProgress& ai_battle_progress() const { return ai_battle_progress_; }
    void reset_ai_battle() { ai_battle_progress_ = {}; }

    BattleStatus fetch_battle_status(const std::string& access_code);
    void mark_battle_story(const std::string& access_code, const std::vector<std::string>& seen);
    void submit_battle(const std::string& access_code, const std::string& song_hash, int difficulty, int stage,
                       int hits, int damage, int power, int chests, int orb_chests, const std::vector<int>& skills);
    bool battle_pending() const {
#if defined(NETWORK_ENABLED)
        return !pending_battle.empty();
#else
        return false;
#endif
    }
    const BattleProgress& battle_progress() const { return battle_progress_; }
    void reset_battle() { battle_progress_ = {}; }

    void shutdown();

private:
    void check_heartbeat();

    bool online = false;
    bool outdated = false;
    bool outdated_notified = false;
    bool tournament = false;
    std::vector<std::string> campaigns;
    std::string news_;
    std::optional<GachaResult> gacha_result;
    bool probing_ = false;
    KinotakeTally kinotake_tally_;
    DonSeat don_seats[2];
    MedalSeat medal_seats[2];
    AIBattleProgress ai_battle_progress_;
    BattleProgress battle_progress_;
    ShopSeat shop_seats[2];
    std::optional<ShopBuyResult> shop_buy_result;
    int reward_shop_pending_count_ = 0;
    int kinotake_pending_count_ = 0;
    int kinotake_leader_ = -1;
#if defined(NETWORK_ENABLED)
    std::optional<cpr::AsyncResponse> pending_heartbeat;
    static constexpr double HEARTBEAT_INTERVAL_MS = 120000.0;
    double last_heartbeat_ms = -HEARTBEAT_INTERVAL_MS;

    std::optional<cpr::AsyncResponse> pending_jump;
    std::optional<std::string> song_jump_result;
    std::optional<int> replay_jump_result;

    std::optional<cpr::AsyncResponse> pending_replay_fetch;
    std::optional<ReplayData> replay_fetch_result;

    std::optional<cpr::AsyncResponse> pending_score_submit;

    std::optional<cpr::AsyncResponse> pending_gacha;

    std::vector<std::pair<int, cpr::AsyncResponse>> pending_kinotake;
    struct PendingDonPoints {
        int seat;
        std::string title;
        cpr::AsyncResponse response;
    };
    std::vector<PendingDonPoints> pending_don_points;
    std::vector<std::pair<int, cpr::AsyncResponse>> pending_medals;
    std::vector<cpr::AsyncResponse> pending_ai_battle;
    std::vector<cpr::AsyncResponse> pending_battle;
    std::vector<cpr::AsyncResponse> pending_posts;
    std::vector<cpr::AsyncResponse> pending_dan;
    std::vector<std::pair<int, cpr::AsyncResponse>> pending_shop;
    std::vector<std::pair<int, cpr::AsyncResponse>> pending_shop_buy;

    std::optional<cpr::AsyncResponse> pending_leaderboard;
    std::string pending_leaderboard_hash;
    std::string next_leaderboard_hash;
    std::map<std::string, std::vector<RankingEntry>> leaderboard_cache;
    std::optional<cpr::AsyncResponse> pending_popular;
    std::optional<std::map<std::string, int>> popular_ranks;
    std::vector<PopularSong> popular_list;
    void request_popular();
    std::optional<cpr::AsyncResponse> pending_top_players;
    std::optional<std::vector<TopPlayer>> top_player_list;
    std::optional<cpr::AsyncResponse> pending_new_songs;
    std::optional<std::vector<PopularSong>> new_song_list;
    void start_leaderboard_fetch(const std::string& hash);

#endif
};

extern NetworkClient network;

PlayerData player_data_from_json(const rapidjson::Value& doc);
std::string input_log_to_json(const InputLog& log);
std::string judge_params_to_json(const JudgeParams& params);
std::string network_endpoint_url(const std::string& endpoint);
std::vector<std::string> network_signed_header_lines(const std::string& method, const std::string& path,
                                                     const std::map<std::string, std::string>& params);
