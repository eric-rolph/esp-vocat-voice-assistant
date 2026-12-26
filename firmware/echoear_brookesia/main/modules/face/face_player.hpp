// Shows the live face on the screen and connects it to the voice, the microphone and the touch screen.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string_view>
#include "face_mind.hpp"

class FacePlayer {
public:
    struct Config {
        void *lvgl_display = nullptr;
        uint32_t h_res = 0;
        uint32_t v_res = 0;
        bool is_spi = false;
    };

    static FacePlayer &get_instance()
    {
        static FacePlayer instance;
        return instance;
    }

    // Does nothing and returns false if this screen isn't 360 x 360 or the face is switched off.
    bool start(const Config &config);
    bool is_available() const
    {
        return is_available_.load();
    }

    // While the face is shown, it draws the whole screen. While hidden, the emote service does.
    void show();
    void hide();
    bool is_shown() const
    {
        return is_shown_.load();
    }

    bool is_visible() const;  // shown, and no other screen such as the settings is open

    bool feel(std::string_view name);
    bool set_coat(int coat);
    int coat() const { return coat_value_.load(); }
    bool set_costume(int costume);
    int costume() const { return costume_value_.load(); }
    bool set_costume_color(int color);
    int costume_color() const { return costume_color_value_.load(); }
    void person_talks(bool talks);
    void hear(const uint8_t *pcm, size_t size);   // microphone, 16 bit
    void voice(const uint8_t *pcm, size_t size);  // its own voice, 24 kHz and 16 bit, as it is handed over for playing
    void quiet();                                 // the voice was cut off
    void barge_in_listening();                    // immediately switch face to listening ring on confirmed barge-in
    void clear_barge_in_listening();              // seamlessly resume talking if Stage-1 ducking un-ducks without cancel
    void reset();                                 // the connection is gone
    void speaks(bool speaks);
    void rest(bool rests);

    void moved(Movement movement);
    void lean(float amount);  // to which side it is held: -1 (left) to 1 (right). The eyes slide there

    void touch_down(int x, int y);
    void touch_move(int x, int y);
    void touch_up(bool is_tap);
    void set_timer(float progress, bool urgent);
    void set_timer_detail(float progress, uint32_t remaining_sec, bool urgent);
    void set_connecting(bool connecting);
    void flash_toast(uint32_t rgb, float progress = 1.0F, float duration_sec = 0.95F, bool rainbow = false);
    bool set_ambient_mode(int mode);
    int ambient_mode() const { return ambient_mode_.load(); }
    bool set_clock_mode(int mode);
    int clock_mode() const { return clock_mode_.load(); }
    void show_badge(std::string_view text, uint32_t accent_rgb, float duration_sec = 3.2F);
    void show_locket(std::string_view text, int icon, uint32_t accent_rgb, float duration_sec = 6.0F);
    void set_clock(int hour24, int minute, bool show);
    void peek_clock(float duration_sec = 6.5F);
    void roll_dice_3d(int sides, int result, int secondary, int count, int flags, uint32_t seed);
    void roll_dice_many(int sides, const int *values, const uint8_t *kept, int n_shown,
                        int total_count, int flags, uint32_t seed);
    void boop();
    void set_laser(int x, int y, bool active);
    void clear_laser();
    void trigger_laser_auto(float duration_sec = 5.5F);
    void toss_treat(int kind);
    bool set_accessory(int mode);
    int accessory() const { return accessory_value_.load(); }
    void trigger_weather_fx(int kind, float duration_sec = 6.5F);
    void set_simon(bool active, int lit_quad, int flash_mode);

private:
    FacePlayer() = default;

    static void draw_task(void *arg);
    static void help_task(void *arg);
    static void send_task(void *arg);
    void draw_bands(int thread, int stop_idx);
    void follow_mouth(float open, uint64_t now_ms);

    Config config_;
    std::atomic<bool> is_available_{false};
    std::atomic<bool> is_shown_{false};
    std::atomic<int> coat_value_{0};
    std::atomic<int> costume_value_{0};
    std::atomic<int> costume_color_value_{0};
    std::atomic<float> timer_progress_{0.0F};
    std::atomic<uint32_t> timer_remaining_sec_{0U};
    std::atomic<bool> timer_urgent_{false};
    std::atomic<bool> connecting_{false};
    std::atomic<int> ambient_mode_{0};
    std::atomic<int> clock_mode_{0};
    std::atomic<int> clock_hour_{-1};
    std::atomic<int> clock_minute_{0};
    std::atomic<bool> clock_show_{false};
    std::atomic<int> accessory_value_{0};
    std::atomic<bool> simon_active_{false};
    std::atomic<int> simon_lit_{-1};
    std::atomic<int> simon_flash_{0};

    std::mutex mutex_;  // for everything below up to the blank line
    FaceMind mind_;
    int coat_ = 0;
    bool coat_dirty_ = false;
    int costume_ = 0;
    bool costume_dirty_ = false;
    int costume_color_ = 0;
    bool costume_color_dirty_ = false;
    bool toast_dirty_ = false;
    uint32_t toast_rgb_ = 0;
    float toast_progress_ = 1.0F;
    float toast_duration_ = 0.95F;
    bool toast_rainbow_ = false;
    bool badge_dirty_ = false;
    char badge_text_[16]{};
    int badge_icon_ = 0;
    uint32_t badge_rgb_ = 0xFFD166;
    float badge_duration_ = 3.2F;
    bool clock_peek_dirty_ = false;
    float clock_peek_duration_ = 6.0F;
    struct PendingDice {
        int sides = 6;
        int16_t values[FACE_MAX_DICE]{};
        uint8_t kept[FACE_MAX_DICE]{};
        int n_shown = 1;
        int total_count = 1;
        int flags = 0;
        uint32_t seed = 0;
    };
    bool dice_dirty_ = false;
    PendingDice pending_dice_{};
    bool boop_dirty_ = false;
    bool laser_dirty_ = false;
    bool laser_on_ = false;
    bool laser_auto_ = false;
    float laser_x_ = 180.0F;
    float laser_y_ = 160.0F;
    float laser_dur_ = 5.5F;
    bool treat_dirty_ = false;
    int treat_kind_ = 0;
    bool accessory_dirty_ = false;
    int accessory_ = 0;
    bool fx_dirty_ = false;
    int fx_kind_ = 0;
    float fx_dur_ = 6.5F;
    float pet_ = 0;
    bool poked_ = false;
    bool is_touched_ = false;
    int touch_x_ = 0;
    int touch_y_ = 0;
    int touch_start_x_ = 0;
    int touch_start_y_ = 0;
    float lean_ = 0;

    std::atomic<int> next_band_{0};
    int dirty_bands_[FACE_H / 8]{};
    int help_stop_ = (FACE_H / 8) - 4;
    // 0 = idle, 1 = frame open for helper, 2 = helper actively drawing bands
    std::atomic<int> help_state_{0};
    void *help_task_ = nullptr;
    void *help_done_ = nullptr;
    void *free_rows_ = nullptr;
    void *ready_rows_ = nullptr;

    // How the mouth moved during this answer, for the log
    uint64_t talk_start_ms_ = 0;
    uint32_t frames_ = 0;
    int openings_ = 0;
    float widest_ = 0;
    bool mouth_is_open_ = false;
};
