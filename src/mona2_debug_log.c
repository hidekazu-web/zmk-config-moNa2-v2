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
 *
 * 2026-12-09 追加: 12-09 14:44 に、本体の処理 (sysworkq) が固まって監視役 (zmk-feature-watchdog)
 * に再起動された。固まっている場所を知るために
 * - 起動時に、監視役が本体に残している記録 (固まり・異常終了・リセット理由) を全部出す
 * - sysworkq が 1.5 秒以上回らないとき、割り込みから、止まっている場所 (関数名) を出す
 * - 入力のスレッドが送信待ちなどで 50ms 以上止まっているとき、止まっている場所を出す
 * - sysworkq の遅れ (400ms 超) を出す
 * 関数名は CONFIG_SYMTAB の表から引く。
 */
#include <stdlib.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/input/input.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/hci.h>
#include <zephyr/kernel_structs.h>
#include <zephyr/linker/linker-defs.h>
#include <zephyr/debug/symtab.h>
#include <cmsis_core.h>

#if IS_ENABLED(CONFIG_ZMK_WATCHDOG)
#include <cormoran/zmk/watchdog.h>
#endif

#include <zmk/event_manager.h>
#include <zmk/events/position_state_changed.h>
#include <zmk/events/layer_state_changed.h>
#include <zmk/events/mouse_gesture_state_changed.h>
#include <zmk/keymap.h>

LOG_MODULE_REGISTER(m2dbg, LOG_LEVEL_INF);

static atomic_t n_xy, sum_xy, n_wheel, n_other;
static atomic_t gesture_active;
static bool was_moving;

/* 止まっている場所を調べるための状態 (タイマーの割り込みと共有) */
static atomic_t last_tick_ms;      /* sysworkq の tick が最後に回った時刻 */
static atomic_t last_input_ms;     /* 入力イベントを最後に受けた時刻 */
static struct k_thread *input_thread; /* 入力のスレッド (最初のイベントで覚える) */

static void m2dbg_input_cb(struct input_event *evt, void *user_data) {
    ARG_UNUSED(user_data);
    if (input_thread == NULL) {
        input_thread = k_current_get();
    }
    atomic_set(&last_input_ms, (atomic_val_t)k_uptime_get_32());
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
    uint32_t tick_now = k_uptime_get_32();
    uint32_t tick_prev = (uint32_t)atomic_set(&last_tick_ms, (atomic_val_t)tick_now);
    if (tick_prev != 0 && (tick_now - tick_prev) > 400) {
        LOG_WRN("syswq late %ums", tick_now - tick_prev - 250);
    }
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

/* ── 止まっている場所の記録 ─────────────────────────────────────── */

struct m2_snap {
    uint32_t pc, lr;
    uint32_t ret[6];
    uint8_t n;
    uint8_t running;
    uint8_t state;
};

static bool m2_is_text(uint32_t v) {
    uint32_t a = v & ~1u;
    return (v & 1u) && a >= (uint32_t)__text_region_start && a < (uint32_t)__text_region_end;
}

/* 割り込みの中から呼ぶ。スレッドが止まっている場所 (pc・lr) と、スタックに残っている
 * 戻り先らしい値を拾う。割り込まれたのがそのスレッドなら今の PSP、そうでなければ
 * 切り替え時に保存された PSP が、例外フレーム {r0-r3,r12,lr,pc,xpsr} を指している。 */
static bool m2_snap_thread(struct k_thread *th, struct m2_snap *s) {
    s->running = (th == _kernel.cpus[0].current);
    uint32_t psp = s->running ? __get_PSP() : th->callee_saved.psp;
    uint32_t lo = (uint32_t)th->stack_info.start;
    uint32_t hi = lo + (uint32_t)th->stack_info.size;
    if ((psp & 3u) || psp < lo || psp + 32u > hi) {
        return false;
    }
    const uint32_t *f = (const uint32_t *)psp;
    s->lr = f[5];
    s->pc = f[6];
    s->n = 0;
    s->state = th->base.thread_state;
    const uint32_t *end = f + 8 + 200;
    for (const uint32_t *p = f + 8; (uint32_t)(p + 1) <= hi && p < end && s->n < 6; p++) {
        if (m2_is_text(*p)) {
            s->ret[s->n++] = *p;
        }
    }
    return true;
}

static const char *m2_sym(uint32_t addr) {
    uint32_t off = 0;
    const char *name = symtab_find_symbol_name((uintptr_t)(addr & ~1u), &off);
    return name ? name : "?";
}

static void m2_log_snap(const char *who, uint32_t ms, struct k_thread *th) {
    struct m2_snap s;
    if (!m2_snap_thread(th, &s)) {
        LOG_WRN("stuck %s %ums (frame unreadable)", who, ms);
        return;
    }
    LOG_WRN("stuck %s %ums run=%d st=0x%02x pc=%s lr=%s", who, ms, s.running, s.state,
            m2_sym(s.pc), m2_sym(s.lr));
    LOG_WRN("stuck %s bt %s < %s < %s < %s < %s < %s", who, s.n > 0 ? m2_sym(s.ret[0]) : "-",
            s.n > 1 ? m2_sym(s.ret[1]) : "-", s.n > 2 ? m2_sym(s.ret[2]) : "-",
            s.n > 3 ? m2_sym(s.ret[3]) : "-", s.n > 4 ? m2_sym(s.ret[4]) : "-",
            s.n > 5 ? m2_sym(s.ret[5]) : "-");

    /* 調べたいスレッドが「動ける状態なのに動いていない」ときは、CPU を使っている側が原因。
     * いま割り込まれたスレッド (名前・場所) と、処理中の割り込み (NVIC の active ビット) を出す。
     * nested=1 は、このタイマー割り込みが別の割り込みの上に乗っている (= 割り込みが CPU を
     * 使い続けている) ことを表す。nRF52840 の番号: 1=RADIO 11=RTC0 17=RTC1 24=SWI4 25=SWI5 */
    struct k_thread *cur = _kernel.cpus[0].current;
    if (cur != NULL && cur != th) {
        struct m2_snap c;
        const char *name = k_thread_name_get(cur);
        int nested = (SCB->ICSR & SCB_ICSR_RETTOBASE_Msk) ? 0 : 1;
        if (m2_snap_thread(cur, &c)) {
            LOG_WRN("stuck %s cpu: thread=%s prio=%d nested=%d iabr=%08x %08x pc=%s lr=%s", who,
                    name ? name : "?", cur->base.prio, nested, (uint32_t)NVIC->IABR[0],
                    (uint32_t)NVIC->IABR[1], m2_sym(c.pc), m2_sym(c.lr));
            LOG_WRN("stuck %s cpu bt %s < %s < %s < %s < %s < %s", who,
                    c.n > 0 ? m2_sym(c.ret[0]) : "-", c.n > 1 ? m2_sym(c.ret[1]) : "-",
                    c.n > 2 ? m2_sym(c.ret[2]) : "-", c.n > 3 ? m2_sym(c.ret[3]) : "-",
                    c.n > 4 ? m2_sym(c.ret[4]) : "-", c.n > 5 ? m2_sym(c.ret[5]) : "-");
        } else {
            LOG_WRN("stuck %s cpu: thread=%s prio=%d nested=%d iabr=%08x %08x (frame unreadable)",
                    who, name ? name : "?", cur->base.prio, nested, (uint32_t)NVIC->IABR[0],
                    (uint32_t)NVIC->IABR[1]);
        }
    }
}

/* 50ms ごとの割り込み。sysworkq と入力のスレッドが止まっていないかを見る。 */
static void m2_watch_expiry(struct k_timer *timer) {
    ARG_UNUSED(timer);
    uint32_t now = k_uptime_get_32();

    /* sysworkq: tick が 1.5 秒・6 秒回らなかった時点で 1 回ずつ出す */
    static uint8_t sys_reported;
    uint32_t tick = (uint32_t)atomic_get(&last_tick_ms);
    if (tick != 0) {
        uint32_t d = now - tick;
        if (d < 1000) {
            sys_reported = 0;
        } else if ((d > 1500 && sys_reported == 0) || (d > 2500 && sys_reported == 1) ||
                   (d > 6000 && sys_reported == 2)) {
            sys_reported++;
            m2_log_snap("syswq", d, &k_sys_work_q.thread);
        }
    }

    /* 入力のスレッド: ふだん待っている場所 (入力の待ち行列) 以外で 2 回続けて待っていたら出す */
    static _wait_q_t *idle_wq;
    static uint8_t blocked_ticks;
    static uint32_t last_report;
    struct k_thread *th = input_thread;
    if (th != NULL) {
        uint8_t st = th->base.thread_state;
        _wait_q_t *wq = th->base.pended_on;
        bool pending = (st & _THREAD_PENDING) != 0;
        bool sleeping = (st & _THREAD_SLEEPING) != 0;
        if (pending && (now - (uint32_t)atomic_get(&last_input_ms)) > 3000) {
            idle_wq = wq; /* 3 秒入力が無いときに待っている場所 = 入力の待ち行列 */
        }
        bool blocked = idle_wq != NULL && (sleeping || (pending && wq != idle_wq));
        if (blocked) {
            if (blocked_ticks < 255) {
                blocked_ticks++;
            }
            if (blocked_ticks == 2 && (now - last_report) > 2000) {
                last_report = now;
                m2_log_snap("input", 50, th);
            }
        } else {
            if (blocked_ticks >= 2) {
                LOG_WRN("input unblocked after ~%ums", (uint32_t)blocked_ticks * 50u);
            }
            blocked_ticks = 0;
        }
    }
}
static K_TIMER_DEFINE(m2_watch_timer, m2_watch_expiry, NULL);

/* ── 監視役が本体に残している記録を出す ─────────────────────────── */
static void m2dbg_incidents(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(m2dbg_incidents_work, m2dbg_incidents);

static void m2dbg_incidents(struct k_work *work) {
    ARG_UNUSED(work);
    static uint8_t round;
#if IS_ENABLED(CONFIG_ZMK_WATCHDOG)
    uint16_t count = zmk_watchdog_store_count();
    LOG_INF("wd incidents count=%u cap=%u stopped=%d", count, zmk_watchdog_store_capacity(),
            zmk_watchdog_store_recording_stopped());
    for (uint16_t i = 0; i < count; i++) {
        struct zmk_watchdog_incident_record rec;
        uint16_t id = 0;
        if (zmk_watchdog_store_get_with_id(i, &rec, &id) != 0) {
            continue;
        }
        switch (rec.type) {
        case ZMK_WATCHDOG_INCIDENT_FREEZE: {
            char q[ZMK_WATCHDOG_QUEUE_NAME_LEN + 1] = {0};
            memcpy(q, rec.detail.freeze.queue_name, ZMK_WATCHDOG_QUEUE_NAME_LEN);
            LOG_INF("wd id=%u ord=%u up=%us FREEZE queue=%s ch=%u", id, rec.boot_ordinal,
                    rec.uptime_s, q, rec.detail.freeze.channel_id);
            break;
        }
        case ZMK_WATCHDOG_INCIDENT_FATAL: {
            char t[ZMK_WATCHDOG_THREAD_NAME_LEN + 1] = {0};
            memcpy(t, rec.detail.fatal.thread_name, ZMK_WATCHDOG_THREAD_NAME_LEN);
            LOG_INF("wd id=%u ord=%u up=%us FATAL reason=%u thread=%s pc=%s lr=%s", id,
                    rec.boot_ordinal, rec.uptime_s, rec.detail.fatal.reason, t,
                    m2_sym(rec.detail.fatal.pc), m2_sym(rec.detail.fatal.lr));
            break;
        }
        default:
            LOG_INF("wd id=%u ord=%u up=%us RESET cause=0x%08x", id, rec.boot_ordinal,
                    rec.uptime_s, rec.detail.reset.cause_bits);
            break;
        }
    }
#endif
    /* 起動直後のログは USB がつながる前で落ちることがあるので、30 秒後にもう一度出す */
    if (round++ == 0) {
        k_work_reschedule(&m2dbg_incidents_work, K_SECONDS(30));
    }
}

static int m2dbg_init(void) {
    k_work_reschedule(&m2dbg_tick_work, K_MSEC(1000));
    k_work_reschedule(&m2dbg_incidents_work, K_SECONDS(4));
    k_timer_start(&m2_watch_timer, K_MSEC(2000), K_MSEC(50));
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
