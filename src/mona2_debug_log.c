/*
 * 原因調査用のログ (2026-11-30)。カーソルが数秒止まる件で、その瞬間に
 * - どのキーが押されたか
 * - どのレイヤーが有効か (SCROLL=9 / MOUSE=10)
 * - マウスジェスチャーが有効か (有効な間はカーソルを止める)
 * - ボールの値がセンサーから出ているか
 * を USB のログに少ない行数で出す。ZMK 本体の DBG ログは量が多すぎて USB が止まったので
 * CONFIG_ZMK_LOGGING_MINIMAL=y と組み合わせて使う。
 *
 * 2026-12-07 追加: Bluetooth が切れて数秒止まる件 (12-06 22:03) のために
 * - Bluetooth の接続・切断 (理由つき)・接続間隔の変更
 * - 1 秒ごとの生存の印 (hb)。行が途切れれば本体が固まっていた、起動からの時間が
 *   戻っていれば再起動した、と分かる
 * も出す。
 */
#include <stdlib.h>
#include <zephyr/kernel.h>
#include <zephyr/input/input.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/hci.h>

#include <zmk/event_manager.h>
#include <zmk/events/position_state_changed.h>
#include <zmk/events/layer_state_changed.h>
#include <zmk/events/mouse_gesture_state_changed.h>
#include <zmk/keymap.h>

LOG_MODULE_REGISTER(m2dbg, LOG_LEVEL_INF);

static atomic_t n_xy, sum_xy, n_wheel, n_other;
static atomic_t gesture_active;
static bool was_moving;

static void m2dbg_input_cb(struct input_event *evt, void *user_data) {
    ARG_UNUSED(user_data);
    if (evt->type != INPUT_EV_REL) {
        return;
    }
    if (evt->code == INPUT_REL_X || evt->code == INPUT_REL_Y) {
        atomic_inc(&n_xy);
        atomic_add(&sum_xy, abs(evt->value));
    } else if (evt->code == INPUT_REL_WHEEL || evt->code == INPUT_REL_HWHEEL) {
        atomic_inc(&n_wheel);
    } else {
        atomic_inc(&n_other);
    }
}
INPUT_CALLBACK_DEFINE(NULL, m2dbg_input_cb, NULL);

static void m2dbg_tick(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(m2dbg_tick_work, m2dbg_tick);

/* 250ms ごと。ボールの値があった区間だけ 1 行出す。止まった最初の区間も 1 行出す。 */
static void m2dbg_tick(struct k_work *work) {
    ARG_UNUSED(work);
    int xy = atomic_set(&n_xy, 0);
    int sum = atomic_set(&sum_xy, 0);
    int wh = atomic_set(&n_wheel, 0);
    int ot = atomic_set(&n_other, 0);
    bool moving = (xy + wh + ot) > 0;
    if (moving) {
        LOG_INF("ball xy=%d abs=%d wheel=%d other=%d layers=0x%03x top=%d gest=%d", xy, sum, wh,
                ot, (unsigned int)zmk_keymap_layer_state(), zmk_keymap_highest_layer_active(),
                (int)atomic_get(&gesture_active));
    } else if (was_moving) {
        LOG_INF("ball idle layers=0x%03x gest=%d", (unsigned int)zmk_keymap_layer_state(),
                (int)atomic_get(&gesture_active));
    }
    was_moving = moving;
    /* 4 回に 1 回 (1 秒ごと) 生存の印を出す */
    static uint8_t hb_div;
    static uint32_t hb_seq;
    if (++hb_div >= 4) {
        hb_div = 0;
        LOG_INF("hb %u", hb_seq++);
    }
    k_work_reschedule(&m2dbg_tick_work, K_MSEC(250));
}

/* Bluetooth の接続の出来事。role: 0=central (左手との接続) / 1=peripheral (Mac などとの接続) */
static int m2dbg_conn_role(struct bt_conn *conn) {
    struct bt_conn_info info;
    if (bt_conn_get_info(conn, &info) != 0) {
        return -1;
    }
    return info.role;
}

static void m2dbg_bt_connected(struct bt_conn *conn, uint8_t err) {
    LOG_INF("bt connected role=%d err=0x%02x", m2dbg_conn_role(conn), err);
}

static void m2dbg_bt_disconnected(struct bt_conn *conn, uint8_t reason) {
    LOG_INF("bt disconnected role=%d reason=0x%02x", m2dbg_conn_role(conn), reason);
}

static void m2dbg_bt_param_updated(struct bt_conn *conn, uint16_t interval, uint16_t latency,
                                   uint16_t timeout) {
    /* interval は 1.25ms 単位、timeout は 10ms 単位 */
    LOG_INF("bt params role=%d interval=%u latency=%u timeout=%u", m2dbg_conn_role(conn),
            interval, latency, timeout);
}

BT_CONN_CB_DEFINE(m2dbg_conn_cb) = {
    .connected = m2dbg_bt_connected,
    .disconnected = m2dbg_bt_disconnected,
    .le_param_updated = m2dbg_bt_param_updated,
};

static int m2dbg_init(void) {
    k_work_reschedule(&m2dbg_tick_work, K_MSEC(1000));
    return 0;
}
SYS_INIT(m2dbg_init, APPLICATION, 99);

static int m2dbg_listener(const zmk_event_t *eh) {
    const struct zmk_position_state_changed *pos = as_zmk_position_state_changed(eh);
    if (pos) {
        LOG_INF("key pos=%d %s layers=0x%03x", pos->position, pos->state ? "down" : "up",
                (unsigned int)zmk_keymap_layer_state());
        return ZMK_EV_EVENT_BUBBLE;
    }
    const struct zmk_layer_state_changed *layer = as_zmk_layer_state_changed(eh);
    if (layer) {
        LOG_INF("layer %d %s layers=0x%03x", layer->layer, layer->state ? "on" : "off",
                (unsigned int)zmk_keymap_layer_state());
        return ZMK_EV_EVENT_BUBBLE;
    }
    const struct zmk_mouse_gesture_state_changed *g = as_zmk_mouse_gesture_state_changed(eh);
    if (g) {
        atomic_set(&gesture_active, g->is_active ? 1 : 0);
        LOG_INF("gesture %s", g->is_active ? "on" : "off");
        return ZMK_EV_EVENT_BUBBLE;
    }
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(m2dbg, m2dbg_listener);
ZMK_SUBSCRIPTION(m2dbg, zmk_position_state_changed);
ZMK_SUBSCRIPTION(m2dbg, zmk_layer_state_changed);
ZMK_SUBSCRIPTION(m2dbg, zmk_mouse_gesture_state_changed);
