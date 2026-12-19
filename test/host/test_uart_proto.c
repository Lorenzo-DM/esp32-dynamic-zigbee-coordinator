/*
 * Copyright (c) 2026 Lorenzo-DM
 * Licensed under the MIT License. See LICENSE file in the project root for full license information.
 *
 * Host-side unit tests for the NDJSON UART protocol (uart_proto.c).
 */

#include "uart_proto.h"
#include <stdio.h>
#include <string.h>

static int g_failures = 0;
static int g_checks = 0;

#define CHECK(cond)                                                            \
    do {                                                                       \
        g_checks++;                                                            \
        if (!(cond)) {                                                         \
            g_failures++;                                                      \
            printf("  FAIL: %s (line %d)\n", #cond, __LINE__);                 \
        }                                                                      \
    } while (0)

static void test_cmd_roundtrip_basic(void) {
    printf("test_cmd_roundtrip_basic\n");
    char buf[512];
    uart_cmd_t cmd;

    // ping
    int n = uart_proto_build_ping(buf, sizeof(buf), 42);
    CHECK(n > 0 && buf[n - 1] == '\n');
    CHECK(uart_proto_parse_cmd(buf, n, &cmd));
    CHECK(cmd.type == UART_CMD_PING && cmd.id == 42);

    // get_status
    n = uart_proto_build_get_status(buf, sizeof(buf), 7);
    CHECK(n > 0 && buf[n - 1] == '\n');
    CHECK(uart_proto_parse_cmd(buf, n, &cmd));
    CHECK(cmd.type == UART_CMD_GET_STATUS && cmd.id == 7);

    // set_time
    n = uart_proto_build_set_time(buf, sizeof(buf), 9, 1766163600LL, "CET-1CEST,M3.5.0,M10.5.0/3");
    CHECK(n > 0 && buf[n - 1] == '\n');
    CHECK(uart_proto_parse_cmd(buf, n, &cmd));
    CHECK(cmd.type == UART_CMD_SET_TIME && cmd.id == 9);
    CHECK(cmd.data.set_time.epoch == 1766163600LL);
    CHECK(strcmp(cmd.data.set_time.tz, "CET-1CEST,M3.5.0,M10.5.0/3") == 0);

    // permit_join
    n = uart_proto_build_permit_join(buf, sizeof(buf), 11, 60);
    CHECK(n > 0 && uart_proto_parse_cmd(buf, n, &cmd));
    CHECK(cmd.type == UART_CMD_PERMIT_JOIN && cmd.id == 11 && cmd.data.permit_join.seconds == 60);

    // permit_join close (0)
    n = uart_proto_build_permit_join(buf, sizeof(buf), 12, 0);
    CHECK(n > 0 && uart_proto_parse_cmd(buf, n, &cmd));
    CHECK(cmd.type == UART_CMD_PERMIT_JOIN && cmd.data.permit_join.seconds == 0);
    CHECK(uart_proto_build_permit_join(buf, sizeof(buf), 13, 255) == -1);
}

static void test_cmd_override(void) {
    printf("test_cmd_override\n");
    char buf[256];
    uart_cmd_t cmd;
    const uint8_t ieee[8] = {0x56, 0x34, 0x12, 0x2a, 0x00, 0x4b, 0x12, 0x00};

    // Global HIGH
    int n = uart_proto_build_override(buf, sizeof(buf), 1, true, NULL, UART_OVERRIDE_HIGH, 0);
    CHECK(n > 0 && uart_proto_parse_cmd(buf, n, &cmd));
    CHECK(cmd.type == UART_CMD_OVERRIDE && cmd.data.override_cmd.all == true);
    CHECK(cmd.data.override_cmd.mode == UART_OVERRIDE_HIGH);

    // Single device custom temp
    n = uart_proto_build_override(buf, sizeof(buf), 2, false, ieee, UART_OVERRIDE_TEMP, 2150);
    CHECK(n > 0 && uart_proto_parse_cmd(buf, n, &cmd));
    CHECK(cmd.type == UART_CMD_OVERRIDE && cmd.data.override_cmd.all == false);
    CHECK(memcmp(cmd.data.override_cmd.ieee, ieee, 8) == 0);
    CHECK(cmd.data.override_cmd.mode == UART_OVERRIDE_TEMP);
    CHECK(cmd.data.override_cmd.temp == 2150);

    // Out-of-range temp rejected by builder and parser
    CHECK(uart_proto_build_override(buf, sizeof(buf), 3, true, NULL, UART_OVERRIDE_TEMP, 9999) == -1);
    const char *bad_temp = "{\"type\":\"override\",\"id\":3,\"ieee\":\"all\",\"mode\":\"temp\",\"temp\":100}\n";
    CHECK(!uart_proto_parse_cmd(bad_temp, (int)strlen(bad_temp), &cmd));

    // Mode "temp" missing "temp" field
    const char *no_temp = "{\"type\":\"override\",\"id\":4,\"ieee\":\"all\",\"mode\":\"temp\"}\n";
    CHECK(!uart_proto_parse_cmd(no_temp, (int)strlen(no_temp), &cmd));
}

static void test_cmd_set_config_multiline(void) {
    printf("test_cmd_set_config_multiline\n");
    // Pretty-printed config with newlines must be flattened into a single NDJSON line.
    const char *pretty =
        "{\n"
        "  \"devices\": [\n"
        "    {\n"
        "      \"name\": \"Living Room\",\n"
        "      \"ieee\": \"00124b002a123456\",\n"
        "      \"enabled\": true,\n"
        "      \"config\": {\n"
        "        \"temp_high\": 2150,\n"
        "        \"temp_low\": 1700,\n"
        "        \"schedule\": [{ \"start\": \"07:00\", \"end\": \"09:00\" }]\n"
        "      }\n"
        "    }\n"
        "  ]\n"
        "}\n";

    char buf[1024];
    int n = uart_proto_build_set_config(buf, sizeof(buf), 55, pretty, (int)strlen(pretty));
    CHECK(n > 0);
    CHECK(buf[n - 1] == '\n');
    // Ensure no embedded newlines before the terminating '\n'
    CHECK(memchr(buf, '\n', (size_t)(n - 1)) == NULL);
    CHECK(memchr(buf, '\r', (size_t)n) == NULL);

    uart_cmd_t cmd;
    CHECK(uart_proto_parse_cmd(buf, n, &cmd));
    CHECK(cmd.type == UART_CMD_SET_CONFIG && cmd.id == 55);
    CHECK(cmd.data.set_config.json != NULL && cmd.data.set_config.len > 0);

    // The extracted slice must parse directly with config_parse_json_into()
    device_config_t devs[MAX_DEVICES];
    int count = 0;
    CHECK(config_parse_json_into(cmd.data.set_config.json, cmd.data.set_config.len, devs, MAX_DEVICES, &count));
    CHECK(count == 1);
    CHECK(strcmp(devs[0].name, "Living Room") == 0);
    CHECK(devs[0].temp_high == 2150 && devs[0].temp_low == 1700);
    CHECK(devs[0].schedule_count == 1);
}

static void test_msg_roundtrip_ack_hello_event(void) {
    printf("test_msg_roundtrip_ack_hello_event\n");
    char buf[512];
    uart_msg_t msg;

    // ack ok
    int n = uart_proto_build_ack(buf, sizeof(buf), 10, true, NULL);
    CHECK(n > 0 && uart_proto_parse_msg(buf, n, &msg));
    CHECK(msg.type == UART_MSG_ACK && msg.data.ack.id == 10 && msg.data.ack.ok == true);
    CHECK(msg.data.ack.err[0] == '\0');

    // ack error with quotes & backslash (tests JSON escaping/unescaping)
    n = uart_proto_build_ack(buf, sizeof(buf), 11, false, "bad \"cfg\" \\ fail");
    CHECK(n > 0 && uart_proto_parse_msg(buf, n, &msg));
    CHECK(msg.type == UART_MSG_ACK && msg.data.ack.id == 11 && msg.data.ack.ok == false);
    CHECK(strcmp(msg.data.ack.err, "bad \"cfg\" \\ fail") == 0);

    // hello
    n = uart_proto_build_hello(buf, sizeof(buf), 0x1a62, 25, true, false);
    CHECK(n > 0 && uart_proto_parse_msg(buf, n, &msg));
    CHECK(msg.type == UART_MSG_HELLO && msg.data.hello.proto == UART_PROTO_VERSION);
    CHECK(msg.data.hello.pan_id == 0x1a62 && msg.data.hello.channel == 25);
    CHECK(msg.data.hello.has_config == true && msg.data.hello.time_valid == false);

    // event device_joined (matched + unmatched)
    const uint8_t ieee[8] = {0x99, 0x88, 0x77, 0x2a, 0x00, 0x4b, 0x12, 0x00};
    n = uart_proto_build_device_joined(buf, sizeof(buf), ieee, 0x5678, true, "Bath \"Main\"");
    CHECK(n > 0 && uart_proto_parse_msg(buf, n, &msg));
    CHECK(msg.type == UART_MSG_EVENT && msg.data.event.kind == UART_EVENT_DEVICE_JOINED);
    CHECK(memcmp(msg.data.event.ieee, ieee, 8) == 0);
    CHECK(msg.data.event.short_addr == 0x5678 && msg.data.event.matched == true);
    CHECK(strcmp(msg.data.event.name, "Bath \"Main\"") == 0);

    n = uart_proto_build_device_joined(buf, sizeof(buf), ieee, 0x1111, false, NULL);
    CHECK(n > 0 && uart_proto_parse_msg(buf, n, &msg));
    CHECK(msg.type == UART_MSG_EVENT && msg.data.event.matched == false && msg.data.event.name[0] == '\0');
}

static void test_msg_roundtrip_status(void) {
    printf("test_msg_roundtrip_status\n");
    uart_status_t st;
    memset(&st, 0, sizeof(st));
    st.id = 77;
    st.uptime = 12345;
    st.time_valid = true;
    st.permit_join_rem = 45;
    st.pan_id = 0xBEEF;
    st.channel = 25;
    st.device_count = 2;

    const uint8_t ieee0[8] = {0x56, 0x34, 0x12, 0x2a, 0x00, 0x4b, 0x12, 0x00};
    strcpy(st.devices[0].name, "Living Room");
    memcpy(st.devices[0].ieee, ieee0, 8);
    st.devices[0].ieee_known = true;
    st.devices[0].enabled = true;
    st.devices[0].connected = true;
    st.devices[0].short_addr = 0x1234;
    st.devices[0].target = 2100;
    st.devices[0].local_temp = 2045;
    st.devices[0].forced = 2200;

    strcpy(st.devices[1].name, "Unpaired");
    st.devices[1].ieee_known = false;
    st.devices[1].enabled = false;
    st.devices[1].connected = false;
    st.devices[1].target = UART_PROTO_TEMP_INVALID;
    st.devices[1].local_temp = UART_PROTO_TEMP_INVALID;
    st.devices[1].forced = 0;

    st.unknown_count = 1;
    const uint8_t ieee_u[8] = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08};
    memcpy(st.unknown[0].ieee, ieee_u, 8);
    st.unknown[0].short_addr = 0x9999;
    st.unknown[0].age_s = 30;

    char buf[2048];
    int n = uart_proto_build_status(buf, sizeof(buf), &st);
    CHECK(n > 0 && buf[n - 1] == '\n');

    uart_msg_t msg;
    CHECK(uart_proto_parse_msg(buf, n, &msg));
    CHECK(msg.type == UART_MSG_STATUS);
    const uart_status_t *out = &msg.data.status;
    CHECK(out->id == 77 && out->uptime == 12345 && out->time_valid == true);
    CHECK(out->permit_join_rem == 45 && out->pan_id == 0xBEEF && out->channel == 25);
    CHECK(out->device_count == 2);
    CHECK(strcmp(out->devices[0].name, "Living Room") == 0);
    CHECK(out->devices[0].ieee_known == true && memcmp(out->devices[0].ieee, ieee0, 8) == 0);
    CHECK(out->devices[0].short_addr == 0x1234 && out->devices[0].target == 2100);
    CHECK(out->devices[0].local_temp == 2045 && out->devices[0].forced == 2200);
    CHECK(out->devices[1].ieee_known == false);
    CHECK(out->devices[1].target == UART_PROTO_TEMP_INVALID);
    CHECK(out->devices[1].local_temp == UART_PROTO_TEMP_INVALID);
    CHECK(out->unknown_count == 1);
    CHECK(memcmp(out->unknown[0].ieee, ieee_u, 8) == 0);
    CHECK(out->unknown[0].short_addr == 0x9999 && out->unknown[0].age_s == 30);
}

static void test_malformed_and_overflow(void) {
    printf("test_malformed_and_overflow\n");
    uart_cmd_t cmd;
    uart_msg_t msg;

    CHECK(!uart_proto_parse_cmd("", 0, &cmd));
    CHECK(!uart_proto_parse_cmd("{not json", 9, &cmd));
    CHECK(!uart_proto_parse_cmd("{\"type\":\"unknown\"}", 18, &cmd));
    CHECK(!uart_proto_parse_cmd("{\"type\":\"set_time\",\"epoch\":-5}", 30, &cmd));
    CHECK(!uart_proto_parse_msg("{\"type\":\"ack\"}", 14, &msg));   // missing "ok"
    CHECK(!uart_proto_parse_msg("{\"type\":\"hello\"}", 16, &msg)); // missing "proto"

    // Trailing / concatenated objects and valueless/unquoted keys must be rejected
    const char *concat = "{\"type\":\"ping\"}{\"type\":\"get_status\"}\n";
    CHECK(!uart_proto_parse_cmd(concat, (int)strlen(concat), &cmd));
    const char *trailing = "{\"type\":\"ping\"} junk\n";
    CHECK(!uart_proto_parse_cmd(trailing, (int)strlen(trailing), &cmd));
    const char *valueless = "{\"type\",\"ping\"}\n";
    CHECK(!uart_proto_parse_cmd(valueless, (int)strlen(valueless), &cmd));
    const char *unquoted = "{type:\"ping\"}\n";
    CHECK(!uart_proto_parse_cmd(unquoted, (int)strlen(unquoted), &cmd));

    // Malformed id must be rejected rather than silently defaulting to 0
    const char *bad_id_cmd = "{\"type\":\"ping\",\"id\":\"abc\"}\n";
    CHECK(!uart_proto_parse_cmd(bad_id_cmd, (int)strlen(bad_id_cmd), &cmd));
    const char *neg_id_cmd = "{\"type\":\"ping\",\"id\":-1}\n";
    CHECK(!uart_proto_parse_cmd(neg_id_cmd, (int)strlen(neg_id_cmd), &cmd));
    const char *bad_id_ack = "{\"type\":\"ack\",\"id\":\"x\",\"ok\":true}\n";
    CHECK(!uart_proto_parse_msg(bad_id_ack, (int)strlen(bad_id_ack), &msg));

    // 64-to-32-bit overflow on hello.proto must be rejected
    const char *proto_ovf = "{\"type\":\"hello\",\"proto\":4294967297}\n";
    CHECK(!uart_proto_parse_msg(proto_ovf, (int)strlen(proto_ovf), &msg));

    // Octal / negative wraparound on u16 fields must not misparse
    const char *octal_pan = "{\"type\":\"hello\",\"proto\":1,\"pan_id\":\"0100\"}\n";
    CHECK(uart_proto_parse_msg(octal_pan, (int)strlen(octal_pan), &msg));
    CHECK(msg.data.hello.pan_id == 100); // decimal 100, not octal 64
    const char *neg_pan = "{\"type\":\"hello\",\"proto\":1,\"pan_id\":\"-4294967295\"}\n";
    CHECK(uart_proto_parse_msg(neg_pan, (int)strlen(neg_pan), &msg));
    CHECK(msg.data.hello.pan_id == 0); // rejected, stays 0

    // CRLF and missing trailing newline
    const char *crlf = "{\"type\":\"ping\",\"id\":5}\r\n";
    CHECK(uart_proto_parse_cmd(crlf, (int)strlen(crlf), &cmd) && cmd.id == 5);
    const char *no_nl = "{\"type\":\"ping\",\"id\":6}";
    CHECK(uart_proto_parse_cmd(no_nl, (int)strlen(no_nl), &cmd) && cmd.id == 6);

    // Control char & \uXXXX escape roundtrip
    char buf[256];
    const char *ctrl_err = "esc:\x1b\t\n\r/\"\\";
    int n = uart_proto_build_ack(buf, sizeof(buf), 99, false, ctrl_err);
    CHECK(n > 0 && uart_proto_parse_msg(buf, n, &msg));
    CHECK(strcmp(msg.data.ack.err, ctrl_err) == 0);

    // Non-ASCII BMP \uXXXX decode (U+00B0 degree symbol -> UTF-8 0xC2 0xB0)
    const char *u_esc = "{\"type\":\"ack\",\"id\":1,\"ok\":false,\"err\":\"21\\u00b0C\"}\n";
    CHECK(uart_proto_parse_msg(u_esc, (int)strlen(u_esc), &msg));
    CHECK(strcmp(msg.data.ack.err, "21\xc2\xb0" "C") == 0);

    // set_config injection, whitespace-only, embedded NUL, and non-object rejection
    CHECK(uart_proto_build_set_config(buf, sizeof(buf), 1, "  \n ", 4) == -1);
    CHECK(uart_proto_build_set_config(buf, sizeof(buf), 1, "[1,2]", 5) == -1);
    const char *inj = "{\"devices\":[]},\"id\":99";
    CHECK(uart_proto_build_set_config(buf, sizeof(buf), 1, inj, (int)strlen(inj)) == -1);
    const char nul_cfg[] = {'{', '\0', '}'};
    CHECK(uart_proto_build_set_config(buf, sizeof(buf), 1, nul_cfg, 3) == -1);

    // Boundary checks on permit_join, override, set_time
    const char *pj_bad = "{\"type\":\"permit_join\",\"seconds\":255}\n";
    CHECK(!uart_proto_parse_cmd(pj_bad, (int)strlen(pj_bad), &cmd));
    CHECK(uart_proto_build_override(buf, sizeof(buf), 1, false, NULL, UART_OVERRIDE_AUTO, 0) == -1);
    CHECK(uart_proto_build_set_time(buf, sizeof(buf), 1, 0, NULL) == -1);
    n = uart_proto_build_set_time(buf, sizeof(buf), 1, 1700000000LL, NULL);
    CHECK(n > 0 && uart_proto_parse_cmd(buf, n, &cmd) && cmd.data.set_time.tz[0] == '\0');

    // Tiny / NULL buffers must return -1 safely without overflowing
    char tiny[8];
    CHECK(uart_proto_build_ping(tiny, sizeof(tiny), 1) == -1);
    CHECK(uart_proto_build_ack(tiny, sizeof(tiny), 1, true, NULL) == -1);
    CHECK(uart_proto_build_ping(NULL, 64, 1) == -1);
    CHECK(uart_proto_build_ping(tiny, 0, 1) == -1);
}

int main(void) {
    test_cmd_roundtrip_basic();
    test_cmd_override();
    test_cmd_set_config_multiline();
    test_msg_roundtrip_ack_hello_event();
    test_msg_roundtrip_status();
    test_malformed_and_overflow();

    printf("\n%d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
