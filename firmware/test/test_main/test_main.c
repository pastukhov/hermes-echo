/*
 * Host harness for the M1-03/M1-04 audio integration in main.c (built on
 * top of the M1-05 button integration).
 *
 * Drives app_tick() with scripted button + microphone input through the
 * fake hw seam and asserts the full state machine path and that
 * captured audio actually reaches the speaker via the loopback path
 * (M1 has no backend yet, see main.c's file header).
 */
#include <stdio.h>
#include <string.h>
#include <arpa/inet.h>

#include <unity.h>

#include "power_policy.h"
#include "button_driver.h"
#include "hardware.h"
#include "http_session.h"
#include "state_machine.h"
#include "playback_occupancy.h"
#include "voice_transport.h"
#include "voice_setup_access.h"
#include "voice_settings.h"
#include "voice_wifi_setup.h"
#include "fakes/hw_fakes.h"

static void test_battery_sleep_policy(void) {
  /* Actual USB reading is 5: VIN and VBAT are both present. */
  for (uint8_t source = 0; source < 8; ++source)
    TEST_ASSERT_EQUAL(source == 4, power_source_is_battery_only(source));
  uint32_t seconds = 99;
  voice_settings_t settings;
  TEST_ASSERT_EQUAL(ESP_OK, voice_settings_load(&settings));
  TEST_ASSERT_EQUAL(30, settings.sleep_timeout_seconds);
  const char *invalid[] = {"", "0", "4", "3601", "-30", "30s", "1.5", "999999999999", " 30"};
  for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i)
    TEST_ASSERT_FALSE(voice_settings_parse_sleep_timeout(invalid[i], &seconds));
  TEST_ASSERT_EQUAL(99, seconds);
  TEST_ASSERT_TRUE(voice_settings_parse_sleep_timeout("5", &seconds));
  TEST_ASSERT_TRUE(voice_settings_parse_sleep_timeout("3600", &seconds));
  TEST_ASSERT_EQUAL(3600, seconds);
  power_policy_t p = {0};
  TEST_ASSERT_FALSE(power_policy_should_sleep(&p, 0, true, false, 30000));
  TEST_ASSERT_FALSE(power_policy_should_sleep(&p, 29999, true, false, 30000));
  TEST_ASSERT_TRUE(power_policy_should_sleep(&p, 30000, true, false, 30000));
  power_policy_reset(&p, 0);
  TEST_ASSERT_FALSE(power_policy_should_sleep(&p, 0, true, false, 60000U));
  TEST_ASSERT_FALSE(power_policy_should_sleep(&p, 59999, true, false, 60000U));
  TEST_ASSERT_TRUE(power_policy_should_sleep(&p, 60000, true, false, 60000U));
  /* USB or an unknown/failed power read cancels the entire idle interval. */
  TEST_ASSERT_FALSE(power_policy_should_sleep(&p, 60001, false, false, 60000U));
  TEST_ASSERT_FALSE(power_policy_should_sleep(&p, 90000, true, false, 60000U));
  TEST_ASSERT_FALSE(power_policy_should_sleep(&p, 150000, true, true, 60000U));
  TEST_ASSERT_FALSE(power_policy_should_sleep(&p, 150001, true, false, 60000U));
  TEST_ASSERT_TRUE(power_policy_should_sleep(&p, 210001, true, false, 60000U));
  /* Activity between PMIC polls and clock wrap both behave correctly. */
  power_policy_reset(&p, UINT32_MAX - 1000);
  TEST_ASSERT_FALSE(power_policy_should_sleep(&p, UINT32_MAX - 1000, true, false, 60000U));
  TEST_ASSERT_FALSE(power_policy_should_sleep(&p, 58998, true, false, 60000U));
  TEST_ASSERT_TRUE(power_policy_should_sleep(&p, 58999, true, false, 60000U));
}

/* app API (declared here; test build has no VOICE_WITH_MAIN, so main() is
 * not compiled into main.c). */
void app_init(void);
void app_init_with_touch(bool touch);
void app_tick(void);
state_t app_state(void);
http_session_state_t app_session_state(void);
bool app_session_aborted(void);
void app_test_simulate_ring_overflow(void);
void app_test_simulate_playback_conn_drop(void);
void app_test_simulate_playback_bad_wav_header(void);
size_t app_playback_position(void);
size_t app_playback_pending_len(void);
size_t app_playback_rb_count(void);

static int failures = 0;

#define CHECK(cond, msg)                                             \
  do {                                                              \
    if (!(cond)) {                                                  \
      printf("FAIL: %s (line %d)\n", msg, __LINE__);                \
      failures++;                                                   \
    }                                                               \
  } while (0)

/* Forward declarations: these scenarios are defined below main() but must
 * be visible to the RUN_TEST() calls inside it. */
static void test_ring_buffer_overflow_recovery(void);
static void test_max_record_seconds_auto_finish(void);
static void test_playback_conn_drop_recovery(void);
static void test_playback_bad_wav_header_recovery(void);
static void test_playback_eof_idle_transition_full_buffer(void);
static void test_playback_eof_idle_transition_near_empty_buffer(void);
static void test_playback_eof_idempotent_no_double_cleanup(void);
static void test_playback_repeated_cycles_no_resource_accumulation(void);
static void test_playback_occupancy_reaches_zero_after_drain_time(void);
static void test_playback_occupancy_edge_cases(void);
static void test_transport_finish_keeps_response_socket(void);
static void test_transport_reopens_after_completed_response(void);
static void test_setup_access_subnet_filter(void);
static void test_setup_access_ipv4_mapped_ipv6_filter(void);
static void tick_to(uint32_t target_ms);

static void test_error_stays_until_fresh_button_tap(void) {
  hw_fake_reset(&g_hw_fake);
  app_init();
  tick_to(60);
  hw_fake_set_button(&g_hw_fake, true);
  tick_to(200);
  TEST_ASSERT_EQUAL(STATE_RECORDING, app_state());
  app_test_simulate_ring_overflow();
  app_tick();
  TEST_ASSERT_EQUAL(STATE_ERROR, app_state());

  tick_to(3000);
  TEST_ASSERT_EQUAL(STATE_ERROR, app_state());
  hw_fake_set_button(&g_hw_fake, false);
  tick_to(3200);
  TEST_ASSERT_EQUAL(STATE_ERROR, app_state());
  hw_fake_set_button(&g_hw_fake, true);
  tick_to(3400);
  TEST_ASSERT_EQUAL(STATE_ERROR, app_state());
  hw_fake_set_button(&g_hw_fake, false);
  tick_to(3600);
  TEST_ASSERT_EQUAL(STATE_IDLE, app_state());
  tick_to(3800);
  TEST_ASSERT_EQUAL(STATE_IDLE, app_state());

  hw_fake_set_button(&g_hw_fake, true);
  tick_to(4000);
  TEST_ASSERT_EQUAL(STATE_RECORDING, app_state());
}

static void test_mac_replaces_saved_device_id(void) {
  voice_settings_t settings = {0};
  strcpy(settings.device_id, "old-custom-id");
  const uint8_t mac[6] = {0x7c, 0xe8, 0xb1, 0xe4, 0xb7, 0x80};
  voice_settings_set_device_id_from_mac(&settings, mac);
  TEST_ASSERT_EQUAL_STRING("7ce8b1e4b780", settings.device_id);
}

static void test_legacy_gateway_migrates_to_base_url(void) {
  voice_settings_t settings = {0};
  strcpy(settings.gateway_url, "http://gateway:8080/api/v1/voice/turn");
  strcpy(settings.device_token, "preserved");
  voice_settings_migrate_gateway(&settings);
  TEST_ASSERT_EQUAL_STRING("http://gateway:8080", settings.gateway_url);
  TEST_ASSERT_EQUAL_STRING("preserved", settings.device_token);
  voice_settings_migrate_gateway(&settings);
  TEST_ASSERT_EQUAL_STRING("http://gateway:8080", settings.gateway_url);
  strcpy(settings.gateway_url, "https://gateway/api/v2/voice/turns");
  voice_settings_migrate_gateway(&settings);
  TEST_ASSERT_EQUAL_STRING("https://gateway", settings.gateway_url);
}

static void test_boot_can_resume_a_saved_voice_turn(void) {
  state_machine_t sm;
  state_machine_init(&sm);
  TEST_ASSERT_TRUE(state_machine_step(&sm, STATE_PROCESSING));
  TEST_ASSERT_EQUAL(STATE_PROCESSING, state_machine_get_state(&sm));
}

static void test_settings_require_device_token_and_base_url(void) {
  voice_settings_t settings = {0};
  strcpy(settings.wifi[0].ssid, "Atitlan");
  strcpy(settings.gateway_url, "http://192.168.1.10:8080");
  strcpy(settings.device_id, "7ce8b1e4b780");
  TEST_ASSERT_FALSE(voice_settings_valid(&settings));
  strcpy(settings.device_token, "device-secret");
  TEST_ASSERT_TRUE(voice_settings_valid(&settings));
  strcpy(settings.gateway_url, "http://192.168.1.10:8080/api/v1/voice/turn");
  TEST_ASSERT_FALSE(voice_settings_valid(&settings));
  strcpy(settings.gateway_url, "http://user@192.168.1.10:8080");
  TEST_ASSERT_FALSE(voice_settings_valid(&settings));
}

static void test_mac_keeps_leading_zeros(void) {
  voice_settings_t settings = {0};
  const uint8_t mac[6] = {0x00, 0x01, 0x0a, 0x10, 0x20, 0xff};
  voice_settings_set_device_id_from_mac(&settings, mac);
  TEST_ASSERT_EQUAL_STRING("00010a1020ff", settings.device_id);
}

static void test_setup_ap_waits_a_minute_while_disconnected(void) {
  voice_wifi_setup_t state;
  voice_wifi_setup_init(&state, true, 1000);
  TEST_ASSERT_FALSE(voice_wifi_setup_should_start_ap(&state, 60999));
  TEST_ASSERT_TRUE(voice_wifi_setup_should_start_ap(&state, 61000));
}

static void test_setup_ap_is_immediate_without_credentials(void) {
  voice_wifi_setup_t state;
  voice_wifi_setup_init(&state, false, 1000);
  TEST_ASSERT_TRUE(voice_wifi_setup_should_start_ap(&state, 1000));
}

static void test_setup_ap_closes_on_ip_and_reopens_after_new_outage(void) {
  voice_wifi_setup_t state;
  voice_wifi_setup_init(&state, true, 0);
  voice_wifi_setup_set_ap_active(&state, true);
  voice_wifi_setup_set_connected(&state, true, 70000);
  TEST_ASSERT_TRUE(voice_wifi_setup_should_stop_ap(&state));
  voice_wifi_setup_set_ap_active(&state, false);
  voice_wifi_setup_set_connected(&state, false, 90000);
  TEST_ASSERT_FALSE(voice_wifi_setup_should_start_ap(&state, 149999));
  TEST_ASSERT_TRUE(voice_wifi_setup_should_start_ap(&state, 150000));
}

static void test_setup_ap_name_uses_last_mac_byte(void) {
  const uint8_t mac[6] = {0x7c, 0xe8, 0xb1, 0xe4, 0xb7, 0x80};
  char ssid[33];
  TEST_ASSERT_TRUE(voice_wifi_setup_ssid(ssid, sizeof(ssid), mac));
  TEST_ASSERT_EQUAL_STRING("Hermes-StickS3-Setup-80", ssid);
}

static void test_setup_ap_name_rejects_short_buffer(void) {
  const uint8_t mac[6] = {0, 0, 0, 0, 0, 0xff};
  char ssid[8];
  TEST_ASSERT_FALSE(voice_wifi_setup_ssid(ssid, sizeof(ssid), mac));
}

static void tick_to(uint32_t target_ms) {
  while (g_hw_fake.clock_ms < target_ms) {
    hw_fake_set_clock(&g_hw_fake, g_hw_fake.clock_ms + 10);
    app_tick();
  }
}

static void acknowledge_error(void) {
  hw_fake_set_button(&g_hw_fake, false);
  tick_to(g_hw_fake.clock_ms + 100);
  hw_fake_set_button(&g_hw_fake, true);
  tick_to(g_hw_fake.clock_ms + 100);
  hw_fake_set_button(&g_hw_fake, false);
  tick_to(g_hw_fake.clock_ms + 100);
}

/* Advance one 10ms tick and return the resulting app state, for tests that
 * need to observe a transient single-tick state (e.g. PROCESSING). */
static state_t step_tick(void) {
  hw_fake_set_clock(&g_hw_fake, g_hw_fake.clock_ms + 10);
  app_tick();
  return app_state();
}

/*
 * Unity plumbing: the scenario below predates Unity adoption and asserts
 * via its own CHECK()/failures counter rather than TEST_ASSERT_*. Wrap it
 * as a single Unity test case instead of rewriting each assertion, so
 * `pio test` reports a real PASS/FAIL instead of just an exit code.
 */
void setUp(void) {}
void tearDown(void) {}

static void test_full_state_machine_scenario(void) {
  hw_fake_reset(&g_hw_fake);
  app_init();

  /* Drive BOOT -> IDLE. */
  tick_to(60);

  CHECK(app_state() == STATE_IDLE, "IDLE after boot");

  /* Script the microphone to have one short phrase ready (M1-03): the
   * loopback buffer should end up with exactly this many bytes. */
  const size_t phrase_bytes = 512;
  hw_fake_set_capture_available(&g_hw_fake, phrase_bytes);
  /* Hold the speaker "still playing" until the test says otherwise, so
   * PLAYING is observable for more than a single tick (see below). */
  hw_fake_set_playback_drained(&g_hw_fake, false);

  /* IDLE -> press button: expect RECORDING and the
   * microphone (M1-03) actually started. */
  hw_fake_set_button(&g_hw_fake, true);
  tick_to(200);
  CHECK(app_state() == STATE_RECORDING, "RECORDING after press");
  CHECK(g_hw_fake.capture_start_calls == 1, "microphone started once on press");
  /* Hold RECORDING long enough to capture the scripted phrase. */
  for (uint32_t t = 200; t < 750; t += 10) {
    hw_fake_set_clock(&g_hw_fake, t);
    app_tick();
  }
  CHECK(g_hw_fake.capture_bytes_read_total == phrase_bytes,
        "all scripted mic audio was captured (M1-03) while RECORDING");

  /* Release: microphone stops, session closes, and the state machine
   * advances RECORDING -> PROCESSING -> PLAYING automatically (M1
   * loopback: there is no backend to wait on, see main.c file header).
   * Step tick-by-tick (not via tick_to, which could run far enough past
   * the transition to skip over observing PROCESSING) through the
   * debounce window and the automatic PROCESSING->PLAYING hop. */
  hw_fake_set_button(&g_hw_fake, false);
  int saw_processing = 0;
  int saw_playing = 0;
  for (int i = 0; i < 40 && !saw_playing; i++) {
    state_t s = step_tick();
    if (s == STATE_PROCESSING) saw_processing = 1;
    if (s == STATE_PLAYING) saw_playing = 1;
  }
  CHECK(g_hw_fake.capture_stop_calls == 1, "microphone stopped once on release");
  CHECK(saw_processing, "state machine passed through PROCESSING");
  CHECK(saw_playing, "state machine reached PLAYING");
  CHECK(g_hw_fake.playback_start_calls == 1, "speaker started once entering PLAYING");

  /* Keep playback open while the speaker has not drained. */
  for (uint32_t i = 0; i < 50; i++) {
    hw_fake_set_clock(&g_hw_fake, g_hw_fake.clock_ms + 10);
    app_tick();
  }
  CHECK(app_state() == STATE_PLAYING, "still PLAYING while hardware has not drained");
  CHECK(g_hw_fake.playback_bytes_written_total == phrase_bytes,
        "every captured byte was handed to the speaker (M1-04 loopback)");

  /* Hardware finally confirms the speaker finished draining -> IDLE. */
  hw_fake_set_playback_drained(&g_hw_fake, true);
  tick_to(g_hw_fake.clock_ms + 100);
  CHECK(app_state() == STATE_IDLE, "IDLE after playback drains");
  CHECK(g_hw_fake.playback_stop_calls == 1, "speaker stopped once after draining");
  CHECK(g_hw_fake.button_reads > 0, "button was polled");

  printf(failures == 0
             ? "OK: BOOT->IDLE->RECORDING->PROCESSING->PLAYING->IDLE + "
               "button + M1-03/M1-04 audio "
               "loopback verified\n"
             : "TEST FAILURES: %d\n",
         failures);
  TEST_ASSERT_EQUAL_INT_MESSAGE(0, failures, "scenario had CHECK() failures, see stdout above");
}

static void test_touch_starts_and_sends_once_per_turn(void) {
  hw_fake_reset(&g_hw_fake);
  app_init_with_touch(true);
  tick_to(100);
  TEST_ASSERT_EQUAL(STATE_IDLE, app_state());

  hw_fake_set_button(&g_hw_fake, true);
  hw_fake_set_playback_drained(&g_hw_fake, false);
  tick_to(200);
  TEST_ASSERT_EQUAL(STATE_RECORDING, app_state());
  TEST_ASSERT_EQUAL(1, g_hw_fake.capture_start_calls);
  hw_fake_set_button(&g_hw_fake, false);
  tick_to(300);
  TEST_ASSERT_EQUAL(STATE_RECORDING, app_state());
  TEST_ASSERT_EQUAL(0, g_hw_fake.capture_stop_calls);

  hw_fake_set_button(&g_hw_fake, true);
  tick_to(310);
  TEST_ASSERT_EQUAL(STATE_PROCESSING, app_state());
  TEST_ASSERT_EQUAL(1, g_hw_fake.capture_stop_calls);
  tick_to(320);
  TEST_ASSERT_EQUAL(STATE_PLAYING, app_state());
  hw_fake_set_button(&g_hw_fake, false);
  tick_to(330);
  hw_fake_set_button(&g_hw_fake, true);
  tick_to(340);
  TEST_ASSERT_EQUAL(STATE_PLAYING, app_state());

  hw_fake_set_playback_drained(&g_hw_fake, true);
  tick_to(450);
  TEST_ASSERT_EQUAL(STATE_IDLE, app_state());
  TEST_ASSERT_EQUAL(1, g_hw_fake.capture_start_calls);
  TEST_ASSERT_EQUAL(1, g_hw_fake.playback_start_calls);
  hw_fake_set_button(&g_hw_fake, false);
  tick_to(460);
  hw_fake_set_button(&g_hw_fake, true);
  tick_to(470);
  TEST_ASSERT_EQUAL(STATE_RECORDING, app_state());
  TEST_ASSERT_EQUAL(2, g_hw_fake.capture_start_calls);
}

static void test_touch_requires_fresh_contact_after_error_and_times_out_after_release(void) {
  hw_fake_reset(&g_hw_fake);
  app_init_with_touch(true);
  tick_to(100);
  hw_fake_set_button(&g_hw_fake, true);
  tick_to(110);
  app_test_simulate_ring_overflow();
  tick_to(120);
  TEST_ASSERT_EQUAL(STATE_ERROR, app_state());
  tick_to(130);
  TEST_ASSERT_EQUAL(STATE_ERROR, app_state());
  acknowledge_error();
  TEST_ASSERT_EQUAL(STATE_IDLE, app_state());

  hw_fake_set_button(&g_hw_fake, true);
  tick_to(g_hw_fake.clock_ms + 10);
  TEST_ASSERT_EQUAL(STATE_RECORDING, app_state());
  uint32_t started = g_hw_fake.clock_ms;
  hw_fake_set_button(&g_hw_fake, false);
  tick_to(started + 10);
  TEST_ASSERT_EQUAL(STATE_RECORDING, app_state());
  hw_fake_set_clock(&g_hw_fake, started + MAX_RECORD_SECONDS_DEFAULT * 1000u);
  app_tick();
  TEST_ASSERT_EQUAL(STATE_PROCESSING, app_state());

  hw_fake_set_button(&g_hw_fake, true);
  hw_fake_set_playback_drained(&g_hw_fake, false);
  TEST_ASSERT_EQUAL(STATE_PLAYING, step_tick());
  hw_fake_set_playback_drained(&g_hw_fake, true);
  tick_to(g_hw_fake.clock_ms + 100);
  TEST_ASSERT_EQUAL(STATE_IDLE, app_state());
  TEST_ASSERT_EQUAL(2, g_hw_fake.capture_start_calls);

}

int main(void) {
  UNITY_BEGIN();
  RUN_TEST(test_touch_starts_and_sends_once_per_turn);
  RUN_TEST(test_touch_requires_fresh_contact_after_error_and_times_out_after_release);
  RUN_TEST(test_battery_sleep_policy);
  RUN_TEST(test_full_state_machine_scenario);
  RUN_TEST(test_ring_buffer_overflow_recovery);
  RUN_TEST(test_max_record_seconds_auto_finish);
  RUN_TEST(test_playback_conn_drop_recovery);
  RUN_TEST(test_playback_bad_wav_header_recovery);
  RUN_TEST(test_playback_eof_idle_transition_full_buffer);
  RUN_TEST(test_playback_eof_idle_transition_near_empty_buffer);
  RUN_TEST(test_playback_eof_idempotent_no_double_cleanup);
  RUN_TEST(test_playback_repeated_cycles_no_resource_accumulation);
  RUN_TEST(test_playback_occupancy_reaches_zero_after_drain_time);
  RUN_TEST(test_playback_occupancy_edge_cases);
  RUN_TEST(test_transport_finish_keeps_response_socket);
  RUN_TEST(test_transport_reopens_after_completed_response);
  RUN_TEST(test_setup_access_subnet_filter);
  RUN_TEST(test_setup_access_ipv4_mapped_ipv6_filter);
  RUN_TEST(test_error_stays_until_fresh_button_tap);
  RUN_TEST(test_mac_replaces_saved_device_id);
  RUN_TEST(test_legacy_gateway_migrates_to_base_url);
  RUN_TEST(test_boot_can_resume_a_saved_voice_turn);
  RUN_TEST(test_settings_require_device_token_and_base_url);
  RUN_TEST(test_mac_keeps_leading_zeros);
  RUN_TEST(test_setup_ap_waits_a_minute_while_disconnected);
  RUN_TEST(test_setup_ap_is_immediate_without_credentials);
  RUN_TEST(test_setup_ap_closes_on_ip_and_reopens_after_new_outage);
  RUN_TEST(test_setup_ap_name_uses_last_mac_byte);
  RUN_TEST(test_setup_ap_name_rejects_short_buffer);
  return UNITY_END();
}

/*
 * Spec section 10: simulate the I2S capture task filling the ring buffer
 * past capacity while recording. The app must stop recording immediately
 * (not keep silently dropping data), stop the microphone (M1-03), close
 * the HTTP session gracefully, show ERROR, then recover to
 * IDLE without a reboot.
 */
static int overflow_failures = 0;

#define OCHECK(cond, msg)                                              \
  do {                                                                \
    if (!(cond)) {                                                    \
      printf("FAIL: %s (line %d)\n", msg, __LINE__);                  \
      overflow_failures++;                                            \
    }                                                                 \
  } while (0)

static void test_ring_buffer_overflow_recovery(void) {
  hw_fake_reset(&g_hw_fake);
  app_init();

  /* BOOT -> IDLE. */
  tick_to(60);
  OCHECK(app_state() == STATE_IDLE, "IDLE after boot");

  /* IDLE -> RECORDING: session must open, microphone must start. */
  hw_fake_set_button(&g_hw_fake, true);
  tick_to(200);
  OCHECK(app_state() == STATE_RECORDING, "RECORDING after press");
  OCHECK(app_session_state() == HTTP_SESSION_OPEN, "session OPEN while recording");
  OCHECK(g_hw_fake.capture_start_calls == 1, "microphone started");

  /* Capture outruns the network: overflow flag goes up (this uses the
   * app.rb network-drain buffer's test hook directly, independent of the
   * hw mic fake -- see app_test_simulate_ring_overflow()). */
  app_test_simulate_ring_overflow();

  /* One tick later: recording must have STOPPED — ERROR, not RECORDING. */
  app_tick();
  OCHECK(app_state() == STATE_ERROR, "ERROR immediately after overflow");
  OCHECK(g_hw_fake.capture_stop_calls == 1, "microphone stopped on overflow");
  /* Graceful close: CLOSED and NOT aborted. */
  OCHECK(app_session_state() == HTTP_SESSION_CLOSED, "session CLOSED after overflow");
  OCHECK(!app_session_aborted(), "session closed gracefully, not aborted");
  /* Error must remain active before the user acknowledges it. */
  for (uint32_t t = 210; t < 290; t += 10) {
    hw_fake_set_clock(&g_hw_fake, t);
    app_tick();
  }
  OCHECK(app_state() == STATE_ERROR, "still ERROR during recovery window");

  /*
   * The user releases the button once the overflow/ERROR indication shows
   * (recording already stopped when the overflow fired). Without this, the
   * release only arms acknowledgement; it must not itself dismiss ERROR.
   */
  hw_fake_set_button(&g_hw_fake, false);

  /* Error remains visible until a separate button tap. */
  tick_to(2000);
  OCHECK(app_state() == STATE_ERROR, "ERROR waits for acknowledgement");
  acknowledge_error();
  OCHECK(app_state() == STATE_IDLE, "IDLE after recovery");
  OCHECK(!app_session_aborted(), "no abort ever happened");

  /* A new recording works after recovery (flag was cleared on start), and
   * the full M1-03/M1-04 loopback round-trip completes back to IDLE. */
  hw_fake_set_button(&g_hw_fake, false);
  tick_to(2200);
  hw_fake_set_button(&g_hw_fake, true);
  tick_to(2400);
  OCHECK(app_state() == STATE_RECORDING, "RECORDING again after recovery");
  OCHECK(app_session_state() == HTTP_SESSION_OPEN, "new session OPEN after recovery");
  OCHECK(g_hw_fake.capture_start_calls == 2, "microphone restarted for new recording");
  hw_fake_set_button(&g_hw_fake, false);
  tick_to(2900);
  OCHECK(app_state() == STATE_IDLE, "full loopback finished back at IDLE after recovery");
  OCHECK(app_session_state() == HTTP_SESSION_CLOSED, "session closed on the recovered recording");

  TEST_ASSERT_EQUAL_INT_MESSAGE(
      0, overflow_failures,
      "overflow scenario had CHECK() failures, see stdout above");
}

/*
 * Spec section 7: a held button must auto-finish at MAX_RECORD_SECONDS
 * (configurable; 600 s default). The button driver fires
 * MAX_RECORD_TIMEOUT, the RECORDING tick treats it like a release, the
 * microphone stops (M1-03), and the HTTP session is closed gracefully.
 */
static int maxrec_failures = 0;

#define MCHECK(cond, msg)                                              \
  do {                                                                \
    if (!(cond)) {                                                    \
      printf("FAIL: %s (line %d)\n", msg, __LINE__);                  \
      maxrec_failures++;                                              \
    }                                                                 \
  } while (0)

static void test_max_record_seconds_auto_finish(void) {
  hw_fake_reset(&g_hw_fake);
  app_init();
  tick_to(60);
  MCHECK(app_state() == STATE_IDLE, "IDLE after boot");

  /* Press and HOLD past MAX_RECORD_SECONDS (600 s default). */
  hw_fake_set_button(&g_hw_fake, true);
  tick_to(200);
  MCHECK(app_state() == STATE_RECORDING, "RECORDING while held");
  MCHECK(app_session_state() == HTTP_SESSION_OPEN, "session OPEN while held");
  MCHECK(g_hw_fake.capture_start_calls == 1, "microphone started for the held recording");

  /* Hold until just past the limit; tick_to advances in 10 ms steps. Once
   * the auto-finish fires the state machine immediately cascades
   * RECORDING -> PROCESSING -> PLAYING -> IDLE on its own (M1 loopback,
   * no backend to wait on) -- release the button the instant recording
   * stops so a still-held button can't immediately retrigger a new press
   * once IDLE is reached and button_reset() re-arms it. */
  int saw_recording_stop = 0;
  for (uint32_t t = g_hw_fake.clock_ms + 10; t <= (MAX_RECORD_SECONDS_DEFAULT + 10u) * 1000u; t += 10) {
    hw_fake_set_clock(&g_hw_fake, t);
    app_tick();
    if (g_hw_fake.capture_stop_calls > 0) {
      saw_recording_stop = 1;
      hw_fake_set_button(&g_hw_fake, false);
      break;
    }
  }
  MCHECK(saw_recording_stop, "auto-finished at MAX_RECORD_SECONDS");
  MCHECK(app_session_state() == HTTP_SESSION_CLOSED, "session closed at limit");
  MCHECK(!app_session_aborted(), "session closed gracefully, not aborted");
  MCHECK(g_hw_fake.capture_stop_calls == 1, "microphone stopped exactly once at the auto-finish limit");

  /* The M1 loopback (M1-03/M1-04) runs the rest of the turn through to
   * completion on its own (no backend to wait on, see main.c). */
  for (int i = 0; i < 40 && app_state() != STATE_IDLE; i++) {
    step_tick();
  }
  MCHECK(app_state() == STATE_IDLE, "IDLE after auto-finished turn");

  TEST_ASSERT_EQUAL_INT_MESSAGE(
      0, maxrec_failures,
      "max-record scenario had CHECK() failures, see stdout above");
}

/*
 * Spec sections 8/13/38: a backend connection drop mid-stream during
 * PLAYING must drive the device PLAYING -> ERROR -> (after
 * a separate button tap) IDLE, without reboot, and without
 * hanging. Structured as a close mirror of
 * test_ring_buffer_overflow_recovery() (the analogous RECORDING-side
 * failure), since both go through the same ERROR/recovery machinery in
 * main.c's enter_state()/acknowledgement path.
 */
static int conn_drop_failures = 0;

#define CDCHECK(cond, msg)                                             \
  do {                                                                 \
    if (!(cond)) {                                                     \
      printf("FAIL: %s (line %d)\n", msg, __LINE__);                   \
      conn_drop_failures++;                                            \
    }                                                                  \
  } while (0)

static void test_playback_conn_drop_recovery(void) {
  hw_fake_reset(&g_hw_fake);
  app_init();

  /* BOOT -> IDLE. */
  tick_to(60);
  CDCHECK(app_state() == STATE_IDLE, "IDLE after boot");

  /* Drive a full turn into PLAYING (M1 loopback): press, script a short
   * phrase, release -> RECORDING -> PROCESSING -> PLAYING. Keep the sink
   * "still playing" so PLAYING is observable for more than a single tick,
   * mirroring test_full_state_machine_scenario's setup. */
  const size_t phrase_bytes = 128;
  hw_fake_set_capture_available(&g_hw_fake, phrase_bytes);
  hw_fake_set_playback_drained(&g_hw_fake, false);
  hw_fake_set_button(&g_hw_fake, true);
  tick_to(200);
  CDCHECK(app_state() == STATE_RECORDING, "RECORDING after press");
  hw_fake_set_button(&g_hw_fake, false);
  int saw_playing = 0;
  for (int i = 0; i < 40 && !saw_playing; i++) {
    if (step_tick() == STATE_PLAYING) saw_playing = 1;
  }
  CDCHECK(saw_playing, "state machine reached PLAYING");
  CDCHECK(g_hw_fake.playback_start_calls == 1, "speaker started once entering PLAYING");

  /* Backend connection drops mid-stream while the reply is being played
   * (the scenario this task's acceptance criteria calls out by name:
   * "обрыв соединения во время стрима ответа"). This must not hang the
   * device -- the very next tick must observe ERROR, not a stuck PLAYING. */
  app_test_simulate_playback_conn_drop();
  app_tick();
  CDCHECK(app_state() == STATE_ERROR, "ERROR immediately after connection drop");
  CDCHECK(g_hw_fake.playback_stop_calls == 1, "speaker stopped on connection drop");

  /* Recovery: ERROR -> IDLE only after a separate button tap. */
  tick_to(g_hw_fake.clock_ms + 2000);
  CDCHECK(app_state() == STATE_ERROR, "ERROR waits for acknowledgement");
  acknowledge_error();
  CDCHECK(app_state() == STATE_IDLE, "IDLE after recovery, no reboot required");

  /* A new turn works after recovery (flags were cleared on the next
   * playback_start()), proving the device is not wedged. */
  hw_fake_set_capture_available(&g_hw_fake, phrase_bytes);
  hw_fake_set_playback_drained(&g_hw_fake, true);
  hw_fake_set_button(&g_hw_fake, true);
  tick_to(g_hw_fake.clock_ms + 200);
  CDCHECK(app_state() == STATE_RECORDING, "RECORDING again after recovery");
  hw_fake_set_button(&g_hw_fake, false);
  int i;
  for (i = 0; i < 60 && app_state() != STATE_IDLE; i++) {
    step_tick();
  }
  CDCHECK(app_state() == STATE_IDLE, "full turn completes back to IDLE after recovery");

  TEST_ASSERT_EQUAL_INT_MESSAGE(
      0, conn_drop_failures,
      "playback connection-drop scenario had CHECK() failures, see stdout above");
}

/*
 * Spec sections 8/13/38: a malformed/incorrect WAV header on the reply must
 * also drive PLAYING -> ERROR, then IDLE on acknowledgement. Same
 * shape as test_playback_conn_drop_recovery() above, just the other
 * sticky flag.
 */
static int bad_wav_failures = 0;

#define WVCHECK(cond, msg)                                             \
  do {                                                                 \
    if (!(cond)) {                                                     \
      printf("FAIL: %s (line %d)\n", msg, __LINE__);                   \
      bad_wav_failures++;                                              \
    }                                                                  \
  } while (0)

static void test_playback_bad_wav_header_recovery(void) {
  hw_fake_reset(&g_hw_fake);
  app_init();

  tick_to(60);
  WVCHECK(app_state() == STATE_IDLE, "IDLE after boot");

  const size_t phrase_bytes = 128;
  hw_fake_set_capture_available(&g_hw_fake, phrase_bytes);
  hw_fake_set_playback_drained(&g_hw_fake, false);
  hw_fake_set_button(&g_hw_fake, true);
  tick_to(200);
  hw_fake_set_button(&g_hw_fake, false);
  int saw_playing = 0;
  for (int i = 0; i < 40 && !saw_playing; i++) {
    if (step_tick() == STATE_PLAYING) saw_playing = 1;
  }
  WVCHECK(saw_playing, "state machine reached PLAYING");

  /* Reply arrives with a malformed WAV header. */
  app_test_simulate_playback_bad_wav_header();
  app_tick();
  WVCHECK(app_state() == STATE_ERROR, "ERROR immediately after bad WAV header");
  WVCHECK(g_hw_fake.playback_stop_calls == 1, "speaker stopped on bad WAV header");

  tick_to(g_hw_fake.clock_ms + 2000);
  WVCHECK(app_state() == STATE_ERROR, "ERROR waits for acknowledgement");
  acknowledge_error();
  WVCHECK(app_state() == STATE_IDLE, "IDLE after recovery, no reboot required");

  TEST_ASSERT_EQUAL_INT_MESSAGE(
      0, bad_wav_failures,
      "playback bad-WAV-header scenario had CHECK() failures, see stdout above");
}

/*
 * Spec section 8 acceptance criteria: PLAYING -> IDLE on EOF must be
 * deterministic (fires within one tick of the last sample being
 * consumed) and must fully release playback resources -- ring buffer,
 * pending chunk, position counter, and the DMA/I2S peripheral -- exactly
 * once, regardless of whether the loopback buffer was still full or
 * nearly empty when EOF was confirmed. These two tests are a close pair:
 * same shape, opposite buffer-fill extremes at the moment of EOF.
 */
static int eof_full_failures = 0;

#define EOFFCHECK(cond, msg)                                           \
  do {                                                                 \
    if (!(cond)) {                                                     \
      printf("FAIL: %s (line %d)\n", msg, __LINE__);                   \
      eof_full_failures++;                                             \
    }                                                                  \
  } while (0)

static void test_playback_eof_idle_transition_full_buffer(void) {
  hw_fake_reset(&g_hw_fake);
  app_init();

  tick_to(60);
  EOFFCHECK(app_state() == STATE_IDLE, "IDLE after boot");

  /* A phrase large enough that it will not entirely drain in a single
   * playback_drain() call while the sink is capped (see write limit
   * below): the loopback buffer is still FULL/near-full the tick EOF
   * ultimately fires, exercising the "buffer full at EOF" case. */
  const size_t phrase_bytes = 4096;
  hw_fake_set_capture_available(&g_hw_fake, phrase_bytes);
  /* Cap what the sink accepts per tick well below the phrase size, so the
   * loopback buffer stays substantially full across multiple PLAYING
   * ticks instead of draining in one shot -- the EOF check must still be
   * exactly one tick after the true last sample is consumed regardless
   * of how many ticks the drain itself took. */
  hw_fake_set_playback_write_limit(&g_hw_fake, 256);
  hw_fake_set_playback_drained(&g_hw_fake, false);
  hw_fake_set_button(&g_hw_fake, true);
  tick_to(200);
  EOFFCHECK(app_state() == STATE_RECORDING, "RECORDING after press");
  hw_fake_set_button(&g_hw_fake, false);
  int saw_playing = 0;
  for (int i = 0; i < 40 && !saw_playing; i++) {
    if (step_tick() == STATE_PLAYING) saw_playing = 1;
  }
  EOFFCHECK(saw_playing, "state machine reached PLAYING");
  EOFFCHECK(g_hw_fake.playback_start_calls == 1, "speaker started once entering PLAYING");

  /* Drive ticks until every byte has been handed to the speaker (ring
   * buffer + pending chunk both empty) but keep hw_audio_playback_drained
   * reporting false a little longer, so the state machine must still be
   * PLAYING -- confirming it does NOT transition early just because the
   * buffer emptied (drain != EOF; EOF also needs the hardware-confirmed
   * drain). */
  int drained_all_bytes = 0;
  for (int i = 0; i < 200 && !drained_all_bytes; i++) {
    app_tick();
    if (app_playback_rb_count() == 0 && app_playback_pending_len() == 0) {
      drained_all_bytes = 1;
    }
  }
  EOFFCHECK(drained_all_bytes, "every byte eventually handed to the speaker");
  EOFFCHECK(app_playback_position() == phrase_bytes,
            "position counter tracked every byte written to the sink");
  EOFFCHECK(app_state() == STATE_PLAYING,
            "still PLAYING: buffer empty but hardware has not confirmed drain yet");

  /* Now the hardware confirms EOF. The very next tick must observe IDLE
   * -- deterministic, one-tick transition, no dependence on how the
   * buffer got drained (it was capped/near-full for most of this test). */
  hw_fake_set_playback_drained(&g_hw_fake, true);
  app_tick();
  EOFFCHECK(app_state() == STATE_IDLE, "IDLE within one tick of confirmed EOF");

  /* Resource cleanup on IDLE entry (spec section 8): ring buffer freed,
   * pending chunk cleared, position counter cleared, DMA/I2S stopped. */
  EOFFCHECK(app_playback_rb_count() == 0, "loopback ring buffer freed/empty after EOF");
  EOFFCHECK(app_playback_pending_len() == 0, "no pending unwritten chunk after EOF");
  EOFFCHECK(app_playback_position() == 0, "playback position counter cleared after EOF");
  EOFFCHECK(g_hw_fake.playback_stop_calls == 1, "DMA/I2S peripheral stopped exactly once after EOF");

  TEST_ASSERT_EQUAL_INT_MESSAGE(
      0, eof_full_failures,
      "EOF full-buffer scenario had CHECK() failures, see stdout above");
}

static int eof_empty_failures = 0;

#define EOFECHECK(cond, msg)                                           \
  do {                                                                 \
    if (!(cond)) {                                                     \
      printf("FAIL: %s (line %d)\n", msg, __LINE__);                   \
      eof_empty_failures++;                                            \
    }                                                                  \
  } while (0)

static void test_playback_eof_idle_transition_near_empty_buffer(void) {
  hw_fake_reset(&g_hw_fake);
  app_init();

  tick_to(60);
  EOFECHECK(app_state() == STATE_IDLE, "IDLE after boot");

  /* A short phrase that fully drains to the sink in a single
   * playback_drain() call (no write limit) -- the loopback buffer is
   * already EMPTY well before EOF is confirmed, exercising the opposite
   * extreme from the full-buffer test above. */
  const size_t phrase_bytes = 64;
  hw_fake_set_capture_available(&g_hw_fake, phrase_bytes);
  hw_fake_set_playback_drained(&g_hw_fake, false);
  hw_fake_set_button(&g_hw_fake, true);
  tick_to(200);
  hw_fake_set_button(&g_hw_fake, false);
  int saw_playing = 0;
  for (int i = 0; i < 40 && !saw_playing; i++) {
    if (step_tick() == STATE_PLAYING) saw_playing = 1;
  }
  EOFECHECK(saw_playing, "state machine reached PLAYING");

  /* One more tick: with no write limit, the whole short phrase drains to
   * the sink immediately -- buffer empty well ahead of EOF confirmation. */
  app_tick();
  EOFECHECK(app_playback_rb_count() == 0, "loopback buffer already empty ahead of EOF");
  EOFECHECK(app_playback_pending_len() == 0, "no pending chunk ahead of EOF");
  EOFECHECK(app_state() == STATE_PLAYING,
            "still PLAYING while hardware has not confirmed drain, even though buffer is empty");

  /* EOF confirmed with an already-empty buffer: must still transition
   * within exactly one tick, same as the full-buffer case. */
  hw_fake_set_playback_drained(&g_hw_fake, true);
  app_tick();
  EOFECHECK(app_state() == STATE_IDLE, "IDLE within one tick of confirmed EOF (near-empty buffer)");
  EOFECHECK(g_hw_fake.playback_stop_calls == 1, "DMA/I2S peripheral stopped after EOF");
  EOFECHECK(app_playback_position() == 0, "playback position counter cleared after EOF");

  TEST_ASSERT_EQUAL_INT_MESSAGE(
      0, eof_empty_failures,
      "EOF near-empty-buffer scenario had CHECK() failures, see stdout above");
}

/*
 * Spec section 8 idempotency requirement: a spurious re-entry of EOF
 * detection while already IDLE must be a no-op -- no double cleanup, no
 * extra hardware stop call, no illegal state transition attempt.
 */
static int eof_idempotent_failures = 0;

#define EOFICHECK(cond, msg)                                           \
  do {                                                                 \
    if (!(cond)) {                                                     \
      printf("FAIL: %s (line %d)\n", msg, __LINE__);                   \
      eof_idempotent_failures++;                                       \
    }                                                                  \
  } while (0)

static void test_playback_eof_idempotent_no_double_cleanup(void) {
  hw_fake_reset(&g_hw_fake);
  app_init();

  tick_to(60);
  const size_t phrase_bytes = 64;
  hw_fake_set_capture_available(&g_hw_fake, phrase_bytes);
  hw_fake_set_playback_drained(&g_hw_fake, true); /* drains immediately */
  hw_fake_set_button(&g_hw_fake, true);
  tick_to(200);
  hw_fake_set_button(&g_hw_fake, false);
  int saw_idle_again = 0;
  for (int i = 0; i < 40 && !saw_idle_again; i++) {
    state_t s = step_tick();
    if (s == STATE_PLAYING) {
      /* Immediately confirmed drained -> transitions back to IDLE next
       * tick or two. */
    }
    if (s == STATE_IDLE && i > 0) {
      saw_idle_again = 1;
    }
  }
  EOFICHECK(saw_idle_again, "full turn completed back to IDLE");
  EOFICHECK(app_state() == STATE_IDLE, "settled in IDLE");
  int stop_calls_at_idle = g_hw_fake.playback_stop_calls;
  EOFICHECK(stop_calls_at_idle >= 1, "playback stopped at least once reaching IDLE");

  /* Spurious re-entry: hw_audio_playback_drained() still reads true (as
   * it naturally would, nothing playing) and IDLE is driven by the
   * IDLE-state button-poll branch, not the PLAYING EOF branch -- ticking
   * further in IDLE must never re-run playback cleanup or re-invoke
   * hw_audio_playback_stop(). This proves entering IDLE from anywhere
   * other than a genuine PLAYING EOF cannot re-trigger the cleanup path. */
  for (int i = 0; i < 5; i++) {
    app_tick();
  }
  EOFICHECK(app_state() == STATE_IDLE, "still IDLE, no-op");
  EOFICHECK(g_hw_fake.playback_stop_calls == stop_calls_at_idle,
            "no additional playback_stop calls from idle-state re-ticking (idempotent)");
  EOFICHECK(app_playback_rb_count() == 0, "ring buffer still empty (idempotent)");
  EOFICHECK(app_playback_pending_len() == 0, "pending chunk still empty (idempotent)");
  EOFICHECK(app_playback_position() == 0, "position counter still cleared (idempotent)");

  TEST_ASSERT_EQUAL_INT_MESSAGE(
      0, eof_idempotent_failures,
      "EOF idempotency scenario had CHECK() failures, see stdout above");
}

/*
 * Spec section 8 acceptance criterion: repeated play/stop cycles must not
 * accumulate resources. Runs several full record/play turns back to back
 * and asserts every one ends with buffers freed and the position counter
 * cleared, and that hw start/stop call counts stay in lockstep (one stop
 * per start -- no leaked "still started" playback sessions).
 */
static int repeat_cycles_failures = 0;

#define RCCHECK(cond, msg)                                             \
  do {                                                                 \
    if (!(cond)) {                                                     \
      printf("FAIL: %s (line %d)\n", msg, __LINE__);                   \
      repeat_cycles_failures++;                                        \
    }                                                                  \
  } while (0)

static void test_playback_repeated_cycles_no_resource_accumulation(void) {
  hw_fake_reset(&g_hw_fake);
  app_init();
  tick_to(60);

  const int num_cycles = 5;
  const size_t phrase_bytes = 96;
  for (int cycle = 0; cycle < num_cycles; cycle++) {
    hw_fake_set_capture_available(&g_hw_fake, phrase_bytes);
    hw_fake_set_playback_drained(&g_hw_fake, false);
    hw_fake_set_button(&g_hw_fake, true);
    tick_to(g_hw_fake.clock_ms + 200);
    RCCHECK(app_state() == STATE_RECORDING, "reached RECORDING this cycle");
    hw_fake_set_button(&g_hw_fake, false);
    int saw_playing = 0;
    for (int i = 0; i < 60 && !saw_playing; i++) {
      if (step_tick() == STATE_PLAYING) saw_playing = 1;
    }
    RCCHECK(saw_playing, "reached PLAYING this cycle");

    /* Let it fully drain, then confirm EOF. */
    for (int i = 0; i < 40 && app_playback_rb_count() > 0; i++) {
      app_tick();
    }
    hw_fake_set_playback_drained(&g_hw_fake, true);
    app_tick();
    RCCHECK(app_state() == STATE_IDLE, "back to IDLE at end of cycle");

    /* No accumulation: resources are exactly as clean after this cycle
     * as after any other -- same zeroed buffer/position, and start/stop
     * counts equal (each cycle starts and stops the speaker exactly
     * once, in lockstep with `cycle + 1`). */
    RCCHECK(app_playback_rb_count() == 0, "ring buffer empty at end of cycle");
    RCCHECK(app_playback_pending_len() == 0, "pending chunk empty at end of cycle");
    RCCHECK(app_playback_position() == 0, "position counter cleared at end of cycle");
    RCCHECK(g_hw_fake.playback_start_calls == cycle + 1,
            "playback started exactly once per cycle, no leak");
    RCCHECK(g_hw_fake.playback_stop_calls == cycle + 1,
            "playback stopped exactly once per cycle, in lockstep with start (no leaked session)");
  }

  TEST_ASSERT_EQUAL_INT_MESSAGE(
      0, repeat_cycles_failures,
      "repeated play/stop cycles had CHECK() failures, see stdout above");
}

/*
 * Reviewer-round-2 defect (see task comment thread): the real-hardware
 * "drained" signal (hw_audio_playback_drained() -> audio_playback_get_
 * buffer_level() == 0) must actually be able to REACH zero once enough
 * wall-clock time has elapsed for the hardware to have played everything
 * that was written, not stay pinned at a fixed non-zero DMA-capacity
 * figure forever. That real-hardware wiring itself (audio_playback.c) is
 * ESP-IDF-only and excluded from the native/host test build (see
 * platformio.ini's build_src_filter), so it cannot be exercised directly
 * here -- but the pure-arithmetic occupancy model it is built on
 * (playback_occupancy.c) has none of those dependencies and IS linked
 * into native. This test is the host-level proof that the model
 * underlying audio_playback_get_buffer_level() is not the old "always
 * constant" defect: occupancy must start at what was written and
 * monotonically fall to exactly zero as simulated time advances at the
 * configured sample rate, matching the real function's behavior 1:1.
 */
static int occupancy_time_failures = 0;

#define OTCHECK(cond, msg)                                             \
  do {                                                                 \
    if (!(cond)) {                                                     \
      printf("FAIL: %s (line %d)\n", msg, __LINE__);                   \
      occupancy_time_failures++;                                       \
    }                                                                  \
  } while (0)

static void test_playback_occupancy_reaches_zero_after_drain_time(void) {
  const int32_t sample_rate = 16000; /* frames/sec, matches DEFAULT_SAMPLE_RATE */
  const uint64_t frames_written = 800; /* 50ms worth at 16kHz */

  /* At t=0 (no time elapsed since playback started): nothing has played
   * yet, so every written frame is still occupying the sink. This is the
   * exact condition that made the old (buggy) implementation permanently
   * report non-zero -- the difference is what happens as time advances
   * below. */
  uint64_t occ_t0 = playback_occupancy_frames(frames_written, 0, sample_rate);
  OTCHECK(occ_t0 == frames_written, "at t=0 occupancy equals everything written");

  /* Halfway through the 50ms of audio (25ms elapsed): half the frames
   * must have been consumed by the hardware. */
  uint64_t occ_half =
      playback_occupancy_frames(frames_written, 25000, sample_rate);
  OTCHECK(occ_half == frames_written / 2,
          "occupancy halves after half the playout duration elapses");

  /* Exactly the full playout duration elapsed: occupancy must reach
   * EXACTLY zero -- this is the critical assertion the old
   * total_dma_buf_size-based implementation could never satisfy (it was a
   * fixed non-zero constant for the life of the channel, so
   * hw_audio_playback_drained() was always false and PLAYING could never
   * transition to IDLE on real hardware). */
  uint64_t occ_full =
      playback_occupancy_frames(frames_written, 50000, sample_rate);
  OTCHECK(occ_full == 0,
          "occupancy reaches exactly zero once the full playout duration has elapsed");

  /* Well past the full duration: still zero, not negative/wrapped (the
   * function takes unsigned frame counts, so this also guards against an
   * underflow regression). */
  uint64_t occ_past =
      playback_occupancy_frames(frames_written, 500000, sample_rate);
  OTCHECK(occ_past == 0, "occupancy stays at zero long after playout finishes");

  TEST_ASSERT_EQUAL_INT_MESSAGE(
      0, occupancy_time_failures,
      "playback occupancy time-based scenario had CHECK() failures, see stdout above");
}

/*
 * Edge cases for playback_occupancy_frames(): invalid sample rate, no
 * time elapsed / negative elapsed (clock not yet advanced this tick),
 * and nothing written yet -- all must return a safe, non-blocking value
 * (0) rather than something that could wedge hw_audio_playback_drained()
 * into permanently reporting "not drained".
 */
static int occupancy_edge_failures = 0;

#define OECHECK(cond, msg)                                             \
  do {                                                                 \
    if (!(cond)) {                                                     \
      printf("FAIL: %s (line %d)\n", msg, __LINE__);                   \
      occupancy_edge_failures++;                                       \
    }                                                                  \
  } while (0)

static void test_playback_occupancy_edge_cases(void) {
  OECHECK(playback_occupancy_frames(1000, 1000000, 0) == 0,
          "sample_rate == 0 returns 0, not a div-by-zero/garbage value");
  OECHECK(playback_occupancy_frames(1000, 1000000, -1) == 0,
          "negative sample_rate returns 0");
  OECHECK(playback_occupancy_frames(0, 0, 16000) == 0,
          "nothing written yet -> zero occupancy");
  OECHECK(playback_occupancy_frames(500, -1000, 16000) == 500,
          "negative elapsed_us (clock hasn't advanced) is clamped to zero elapsed, "
          "not treated as future time / negative occupancy");

  TEST_ASSERT_EQUAL_INT_MESSAGE(
      0, occupancy_edge_failures,
      "playback occupancy edge-case scenario had CHECK() failures, see stdout above");
}

typedef struct { int begins, finishes, polls, aborted; } transport_probe_t;
static voice_transport_result_t probe_begin(voice_transport_t *t) { ((transport_probe_t *)t->ctx)->begins++; return VOICE_TRANSPORT_OK; }
static voice_transport_write_result_t probe_write(voice_transport_t *t, const uint8_t *d, size_t n) { (void)d; return (voice_transport_write_result_t){n, VOICE_TRANSPORT_OK}; }
static voice_transport_result_t probe_finish(voice_transport_t *t) { ((transport_probe_t *)t->ctx)->finishes++; return VOICE_TRANSPORT_OK; }
static voice_transport_result_t probe_poll(voice_transport_t *t, uint8_t *d, size_t n, size_t *got) { (void)d; (void)n; ((transport_probe_t *)t->ctx)->polls++; *got = 0; return VOICE_TRANSPORT_EOF; }
static void probe_abort(voice_transport_t *t) { ((transport_probe_t *)t->ctx)->aborted++; }

static void test_transport_finish_keeps_response_socket(void) {
  transport_probe_t probe = {0};
  const voice_transport_ops_t ops = {probe_begin, probe_write, probe_finish, probe_poll, probe_abort};
  voice_transport_t t = {.ops = &ops, .ctx = &probe};
  uint8_t pcm = 0, response = 0; size_t got = 0;
  TEST_ASSERT_EQUAL(VOICE_TRANSPORT_OK, voice_transport_begin(&t));
  TEST_ASSERT_EQUAL_UINT(1, voice_transport_write(&t, &pcm, 1).accepted_bytes);
  TEST_ASSERT_EQUAL(VOICE_TRANSPORT_OK, voice_transport_finish(&t));
  TEST_ASSERT_EQUAL(VOICE_TRANSPORT_EOF, voice_transport_poll(&t, &response, 1, &got));
  TEST_ASSERT_EQUAL_INT(1, probe.begins);
  TEST_ASSERT_EQUAL_INT(1, probe.finishes);
  TEST_ASSERT_EQUAL_INT(1, probe.polls);
  TEST_ASSERT_EQUAL_INT(0, probe.aborted);
}

static void test_transport_reopens_after_completed_response(void) {
  transport_probe_t probe = {0};
  const voice_transport_ops_t ops = {probe_begin, probe_write, probe_finish, probe_poll, probe_abort};
  voice_transport_t transport = {.ops = &ops, .ctx = &probe};
  http_session_t session = {0};
  uint8_t pcm = 0, response = 0;
  size_t got = 0;

  http_session_bind_transport(&session, &transport);
  http_session_init(&session);
  TEST_ASSERT_TRUE(http_session_open(&session));
  TEST_ASSERT_EQUAL_UINT(1, http_session_write(&session, &pcm, 1));
  TEST_ASSERT_TRUE(http_session_close(&session));
  TEST_ASSERT_EQUAL(VOICE_TRANSPORT_EOF,
                    http_session_poll(&session, &response, 1, &got));
  TEST_ASSERT_EQUAL_INT(0, probe.aborted);

  http_session_init(&session);
  TEST_ASSERT_TRUE(http_session_open(&session));
  TEST_ASSERT_EQUAL_UINT(1, http_session_write(&session, &pcm, 1));
  TEST_ASSERT_TRUE(http_session_close(&session));
  TEST_ASSERT_EQUAL_INT(2, probe.begins);
  TEST_ASSERT_EQUAL_INT(2, probe.finishes);
  TEST_ASSERT_EQUAL_INT(1, probe.aborted);
}

static uint32_t test_ipv4(const char *text) {
  struct in_addr address;
  TEST_ASSERT_EQUAL_INT(1, inet_pton(AF_INET, text, &address));
  return ntohl(address.s_addr);
}

static void test_setup_access_subnet_filter(void) {
  const uint8_t client[] = {192, 168, 4, 23};
  TEST_ASSERT_TRUE(voice_setup_ipv4_allowed(AF_INET, client, test_ipv4("192.168.4.1"),
                                            test_ipv4("255.255.255.0")));
  TEST_ASSERT_FALSE(voice_setup_ipv4_allowed(AF_INET, (const uint8_t[]){192, 168, 5, 23},
                                             test_ipv4("192.168.4.1"),
                                             test_ipv4("255.255.255.0")));
}

static void test_setup_access_ipv4_mapped_ipv6_filter(void) {
  const uint8_t client[] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff, 192, 168, 4, 23};
  TEST_ASSERT_TRUE(voice_setup_ipv4_allowed(AF_INET6, client, test_ipv4("192.168.4.1"),
                                            test_ipv4("255.255.255.0")));
  TEST_ASSERT_FALSE(voice_setup_ipv4_allowed(AF_INET6, (const uint8_t[16]){0},
                                              test_ipv4("192.168.4.1"),
                                              test_ipv4("255.255.255.0")));
}
