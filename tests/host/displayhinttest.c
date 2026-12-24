// SPDX-License-Identifier: GPL-3.0-or-later
//
// Host test for display.c ADPF idle power-efficiency transitions and local touch wake ordering:
//   aarch64-linux-android33-clang -std=gnu11 -O2 -static -ffunction-sections -fdata-sections \
//     -Wl,--gc-sections tests/host/displayhinttest.c -o build/host/displayhinttest
#include "../../app/jni/display.c"
#include <assert.h>
#include <stdio.h>

static _Atomic int64_t g_test_now_ns;
static _Atomic int g_pref_calls;
static _Atomic int g_pref_last;
static int g_pref_history[32];
static atomic_int g_wake_done;

static int64_t test_clock(void) { return atomic_load_explicit(&g_test_now_ns, memory_order_acquire); }

static int fake_prefer_power_eff(APerformanceHintSession* session, bool enabled) {
  (void)session;
  int idx = atomic_fetch_add_explicit(&g_pref_calls, 1, memory_order_acq_rel);
  if (idx < (int)(sizeof g_pref_history / sizeof g_pref_history[0])) {
    g_pref_history[idx] = enabled ? 1 : 0;
  }
  atomic_store_explicit(&g_pref_last, enabled ? 1 : 0, memory_order_release);
  return 0;
}

static void reset_hint_state(int64_t start_ns) {
  static char fake_session_obj;
  atomic_store_explicit(&g_test_now_ns, start_ns, memory_order_release);
  atomic_store_explicit(&g_pref_calls, 0, memory_order_release);
  atomic_store_explicit(&g_pref_last, -1, memory_order_release);
  memset(g_pref_history, 0, sizeof g_pref_history);
  g_hint_session = (APerformanceHintSession*)&fake_session_obj;
  g_hint_prefer_power_eff = fake_prefer_power_eff;
  g_hint_idle = (struct HintIdlePolicy){.last_active_ns = start_ns, .last_frame_ns = 0, .power_eff = -1};
  atomic_store(&g_touch_boost_at, 0);
  atomic_store(&g_touch_boost_pending, 0);
  hint_set_power_eff(0);
  assert(atomic_load(&g_pref_calls) == 1 && g_pref_history[0] == 0);
}

struct WaitArgs {
  int sock_fd;
  int wake_fd;
  int64_t (*clock_fn)(void);
};

static void* wait_thread(void* arg) {
  struct WaitArgs* a = (struct WaitArgs*)arg;
  hint_wait_for_packet(a->sock_fd, a->wake_fd, a->clock_fn);
  atomic_store(&g_wake_done, 1);
  return NULL;
}

// Sparse ~100 ms idle Home Screen updates must still enter power-efficiency mode after 1.5 s,
// then restore performance mode immediately when 30 Hz+ animation or an expensive frame starts.
static void test_sparse_idle_and_animation(void) {
  const int64_t ms = 1000000LL;
  reset_hint_state(1000 * ms);

  // 14 sparse 100 ms updates (1.4 s total): still within kHintIdleMs.
  for (int i = 1; i <= 14; ++i) {
    g_test_now_ns = (1000 + i * 100) * ms;
    int want = hint_idle_on_frame(&g_hint_idle, g_test_now_ns, 2 * ms);
    if (want == 0 || want == 1) hint_set_power_eff(want);
  }
  assert(g_hint_idle.power_eff == 0 && g_pref_calls == 1);

  // 15th sparse 100 ms update (1.5 s since last active): enters power efficiency.
  g_test_now_ns = 2500 * ms;
  int want = hint_idle_on_frame(&g_hint_idle, g_test_now_ns, 2 * ms);
  assert(want == 1);
  hint_set_power_eff(want);
  assert(g_hint_idle.power_eff == 1 && g_pref_calls == 2 && g_pref_history[1] == 1);

  // Continued 100 ms idle updates stay in power efficiency.
  for (int i = 1; i <= 5; ++i) {
    g_test_now_ns = (2500 + i * 100) * ms;
    want = hint_idle_on_frame(&g_hint_idle, g_test_now_ns, 2 * ms);
    if (want == 0 || want == 1) hint_set_power_eff(want);
  }
  assert(g_hint_idle.power_eff == 1 && g_pref_calls == 2);

  // 30 Hz animation (~33 ms gap <= 50 ms) immediately leaves power efficiency.
  g_test_now_ns += 33 * ms;
  want = hint_idle_on_frame(&g_hint_idle, g_test_now_ns, 2 * ms);
  assert(want == 0);
  hint_set_power_eff(want);
  assert(g_hint_idle.power_eff == 0 && g_pref_calls == 3 && g_pref_history[2] == 0);

  // Idle again via silence + touch wake check via hint_idle_on_frame after 2 s.
  g_test_now_ns += 2000 * ms;
  want = hint_idle_on_frame(&g_hint_idle, g_test_now_ns, 2 * ms);
  assert(want == 1);
  hint_set_power_eff(want);
  assert(g_hint_idle.power_eff == 1);

  // Slow but expensive frame (work > gap/2) also exits power efficiency.
  g_test_now_ns += 100 * ms;
  want = hint_idle_on_frame(&g_hint_idle, g_test_now_ns, 60 * ms);
  assert(want == 0);
  hint_set_power_eff(want);
  assert(g_hint_idle.power_eff == 0);
}

// After 1.5 s of silence, the listener enters power efficiency and blocks on {fd, wake_fd}.
// A local touch wake must restore performance mode immediately BEFORE the first frame arrives.
static void test_idle_touch_wake_before_first_frame(void) {
  const int64_t ms = 1000000LL;
  int pair[2];
  assert(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair) == 0);
  int wfd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
  assert(wfd >= 0);

  // Start already 1.6 s past last_active_ns so hint_wait_for_packet immediately enters power_eff=1
  // and sleeps in poll(..., -1) waiting on {pair[0], wfd}.
  reset_hint_state(1000 * ms);
  g_test_now_ns = 2600 * ms;
  atomic_store(&g_wake_done, 0);

  struct WaitArgs args = {.sock_fd = pair[0], .wake_fd = wfd, .clock_fn = test_clock};
  pthread_t th;
  assert(pthread_create(&th, NULL, wait_thread, &args) == 0);

  // Wait briefly for listener to enter power-efficiency mode and block.
  for (int i = 0; i < 200 && atomic_load_explicit(&g_pref_last, memory_order_acquire) != 1; ++i)
    usleep(1000);
  assert(atomic_load(&g_pref_last) == 1 && atomic_load(&g_pref_calls) == 2 && g_pref_history[1] == 1);
  assert(atomic_load(&g_wake_done) == 0);

  // Signal touch-down WITHOUT sending a frame yet. Listener must wake immediately, clear
  // g_touch_boost_pending, and restore performance mode (power_eff=0) while still waiting for a frame.
  const int64_t wake_ns = 2700 * ms;
  atomic_store_explicit(&g_test_now_ns, wake_ns, memory_order_release);
  atomic_store_explicit(&g_touch_boost_at, wake_ns, memory_order_release);
  atomic_store_explicit(&g_touch_boost_pending, 1, memory_order_release);
  uint64_t one = 1;
  assert(write(wfd, &one, sizeof one) == (ssize_t)sizeof one);

  for (int i = 0; i < 200 && atomic_load_explicit(&g_pref_last, memory_order_acquire) != 0; ++i)
    usleep(1000);
  assert(atomic_load(&g_pref_last) == 0 && atomic_load(&g_pref_calls) == 3 && g_pref_history[2] == 0);
  assert(atomic_load(&g_touch_boost_pending) == 0);
  assert(atomic_load(&g_wake_done) == 0);

  // Now send the first frame packet: hint_wait_for_packet returns with performance mode already active.
  struct DisplayPacket pkt = {kDisplayFrame, 1, 0, 1, 0};
  assert(send(pair[1], &pkt, sizeof pkt, 0) == (ssize_t)sizeof pkt);
  assert(pthread_join(th, NULL) == 0);
  assert(atomic_load(&g_wake_done) == 1 && g_hint_idle.power_eff == 0);

  close(wfd);
  close(pair[0]);
  close(pair[1]);
}

int main(void) {
  test_sparse_idle_and_animation();
  test_idle_touch_wake_before_first_frame();
  puts("displayhinttest: ok");
  return 0;
}
