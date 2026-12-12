#include "hid_mouse_device.h"

#include <stddef.h>

#include "tusb.h"

// 相対マウス側に、こちらが積んだパケットがまだホストへ引き取られていない
// かもしれない状態を避けるための記録。
//
// tud_hid_n_ready() が false になる理由は 2 つある。
//   1. 直前に積んだパケットがホストの次のポーリングで引き取られるのを待つ
//      一時的な busy。
//   2. ホストがこのインターフェースを読んでいないための恒久的な busy。
//      Linux の usbhid は IN URB を hid_device を開いている間しか出さない
//      ので、対象側にマウスの読み手がいない間はこれが普通に起きる。
// 2 の間は何を積んでも完了しない。したがって「誰も要求していない解放
// レポートでエンドポイントを埋めない」ことが唯一の防御になる。再生開始
// (PLAY_START) は all-release を通るので、そこで無条件に 5 バイトを積むと、
// 同じ main ループ反復で送るタイムライン先頭の相対マウスイベントが、
// 自分で積んだ無関係なパケットとエンドポイントを取り合って止まる。
static bool rel_buttons_held;

// buttons はレポート先頭バイトの下位 5 bit。
static bool rel_report_holds_buttons(const uint8_t *report) {
    return (report[0] & 0x1Fu) != 0u;
}

// HID インスタンス: 0 = ブートキーボード, 1 = 相対マウス, 2 = 絶対マウス。
// どちらもレポート ID は使わない。
bool pico_hid_mouse_send_rel(const uint8_t *report, size_t report_len) {
    if (report == NULL || report_len != PICO_HID_MOUSE_REL_REPORT_LEN) {
        return false;
    }
    if (!tud_hid_n_ready(1u)) {
        return false;
    }
    const bool ok = tud_hid_n_report(1u, 0u, report, (uint16_t)report_len);
    if (ok) {
        // ホストへ載ったレポートのボタン状態だけを追う。送れなかったレポート
        // は届いていないので、状態を進めてはいけない。
        rel_buttons_held = rel_report_holds_buttons(report);
    }
    return ok;
}

bool pico_hid_mouse_send_abs(const uint8_t *report, size_t report_len) {
    if (report == NULL || report_len != PICO_HID_MOUSE_ABS_REPORT_LEN) {
        return false;
    }
    if (!tud_hid_n_ready(2u)) {
        return false;
    }
    return tud_hid_n_report(2u, 0u, report, (uint16_t)report_len);
}

// レポート長で相対／絶対を振り分ける。
bool pico_hid_mouse_send_report(const uint8_t *report, size_t report_len) {
    return pico_hid_mouse_send_rel(report, report_len) ||
           pico_hid_mouse_send_abs(report, report_len);
}

// 押下中の相対マウスボタンが無ければ何も送らない（冪等）。
bool pico_hid_mouse_send_release(void) {
    if (!rel_buttons_held) {
        return true;
    }
    const uint8_t rel[PICO_HID_MOUSE_REL_REPORT_LEN] = {0u, 0u, 0u, 0u, 0u};
    return pico_hid_mouse_send_rel(rel, sizeof(rel));
}
