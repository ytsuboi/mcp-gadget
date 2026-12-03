// ステータス画面と設定画面を Mac で描いて PNG にする（実機なしで配置を確かめる。firmware/main/ui/ui_pages.cpp を使う）
//   ./build.sh && ./render 800 480 out   → out/status.pgm、out/settings.pgm
#include <FreeInkUIDisplayTarget.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ui_pages.h"

void ui_env_model(UiModel *m)
{
    memset(m, 0, sizeof(*m));
    strcpy(m->state, "READY");
    strcpy(m->detail, "Ask your AI to draw something.");
    strcpy(m->name, "Sticky");
    m->wifi = true;
    m->battery_ok = true;
    m->pct = 82;
    m->mv = 3980;
    m->wifi_state = UI_WIFI_CONNECTED;
    strcpy(m->wifi_ssid, "example");
    strcpy(m->wifi_ip, "192.168.1.20");
    m->sleep_s = 120;
    strcpy(m->version, "0.5.0");
    strcpy(m->mac, "AA:BB:CC:DD:EE:FF");
    strcpy(m->relay_host, "relay.example.com");
    m->can_restore = true;
    m->touch = getenv("NO_TOUCH") == nullptr; // NO_TOUCH=1 で E1001 / E1002 のように丸印を出さない
}
int64_t ui_env_now_us(void) { return 0; }
void ui_env_scan(void) {}
void ui_env_join(const char *, const char *, bool) {}
void ui_env_forget(const char *) {}
void ui_env_set_sleep(int) {}
void ui_env_sleep_now(void) {}
void ui_env_power_off(void) {}
void ui_env_restore_image(void) {}

static void save(const uint8_t *fb, int pw, int ph, const char *path)
{
    FILE *f = fopen(path, "wb");
    fprintf(f, "P5\n%d %d\n255\n", pw, ph);
    for (int y = 0; y < ph; y++)
        for (int x = 0; x < pw; x++) fputc((fb[y * (pw / 8) + x / 8] & (0x80 >> (x & 7))) ? 255 : 0, f);
    fclose(f);
}

int main(int argc, char **argv)
{
    int pw = argc > 1 ? atoi(argv[1]) : 800, ph = argc > 2 ? atoi(argv[2]) : 480; // パネルの向きの大きさ
    const char *out = argc > 3 ? argv[3] : "out";
    bool portrait = argc > 4 && !strcmp(argv[4], "portrait"); // Sticky（800x480 のパネルを縦に回す）
    static uint8_t fb[800 / 8 * 800];
    freeink::ui::DisplayTarget t(fb, pw, ph, pw / 8,
                                 portrait ? freeink::ui::Orientation::Portrait : freeink::ui::Orientation::LandscapeCounterClockwise);
    static ui::App app(t, t.deviceContext());
    ui::pages_setup(app, t);
    char path[256];
    for (int page = 0; page < 2; page++) {
        ui::pages_show_settings(page == 1);
        ui::pages_tick();
        memset(fb, 0xFF, sizeof(fb));
        app.render(freeink::ui::InputSnapshot{});
        snprintf(path, sizeof(path), "%s/%s.pgm", out, page ? "settings" : "status");
        save(fb, pw, ph, path);
        printf("%s\n", path);
    }
    return 0;
}
