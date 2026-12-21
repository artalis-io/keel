#include "utest.h"
#include "../../../src/protocols/http/http_conn_internal.h"
#include <keel/websocket.h>
#include <keel/websocket_server.h>
#include "../../../src/protocols/websocket/websocket_server_internal.h"
#include <keel/http_connection.h>
#include <keel/allocator.h>
#include <string.h>
#include <stdint.h>
#include "net_compat.h"
#include <keel/http_server.h>
#include <keel/timer.h>

/* Pull in internal headers for direct testing */
#include "sha1.h"
#include "base64.h"
#include "utf8.h"

/* ═══════════════════════════════════════════════════════════════════
 * SHA-1 tests
 * ═══════════════════════════════════════════════════════════════════ */

UTEST(sha1, empty_string) {
    uint8_t out[20];
    kl_sha1("", 0, out);
    /* SHA-1("") = da39a3ee 5e6b4b0d 3255bfef 95601890 afd80709 */
    uint8_t expected[] = {
        0xda, 0x39, 0xa3, 0xee, 0x5e, 0x6b, 0x4b, 0x0d,
        0x32, 0x55, 0xbf, 0xef, 0x95, 0x60, 0x18, 0x90,
        0xaf, 0xd8, 0x07, 0x09
    };
    ASSERT_TRUE(memcmp(out, expected, 20) == 0);
}

UTEST(sha1, abc) {
    uint8_t out[20];
    kl_sha1("abc", 3, out);
    /* SHA-1("abc") = a9993e36 4706816a ba3e2571 7850c26c 9cd0d89d */
    uint8_t expected[] = {
        0xa9, 0x99, 0x3e, 0x36, 0x47, 0x06, 0x81, 0x6a,
        0xba, 0x3e, 0x25, 0x71, 0x78, 0x50, 0xc2, 0x6c,
        0x9c, 0xd0, 0xd8, 0x9d
    };
    ASSERT_TRUE(memcmp(out, expected, 20) == 0);
}

UTEST(sha1, long_input) {
    /* SHA-1("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq") */
    const char *input = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    uint8_t out[20];
    kl_sha1(input, strlen(input), out);
    uint8_t expected[] = {
        0x84, 0x98, 0x3e, 0x44, 0x1c, 0x3b, 0xd2, 0x6e,
        0xba, 0xae, 0x4a, 0xa1, 0xf9, 0x51, 0x29, 0xe5,
        0xe5, 0x46, 0x70, 0xf1
    };
    ASSERT_TRUE(memcmp(out, expected, 20) == 0);
}

/* ═══════════════════════════════════════════════════════════════════
 * Base64 tests
 * ═══════════════════════════════════════════════════════════════════ */

UTEST(base64, empty) {
    char out[8];
    size_t len;
    kl_base64_encode((const uint8_t *)"", 0, out, &len);
    ASSERT_EQ(len, (size_t)0);
    ASSERT_STREQ(out, "");
}

UTEST(base64, hello) {
    char out[16];
    size_t len;
    kl_base64_encode((const uint8_t *)"hello", 5, out, &len);
    ASSERT_EQ(len, (size_t)8);
    ASSERT_STREQ(out, "aGVsbG8=");
}

UTEST(base64, sha1_output) {
    /* Base64 of the SHA-1("abc") hash */
    uint8_t sha1_abc[] = {
        0xa9, 0x99, 0x3e, 0x36, 0x47, 0x06, 0x81, 0x6a,
        0xba, 0x3e, 0x25, 0x71, 0x78, 0x50, 0xc2, 0x6c,
        0x9c, 0xd0, 0xd8, 0x9d
    };
    char out[32];
    size_t len;
    kl_base64_encode(sha1_abc, 20, out, &len);
    ASSERT_EQ(len, (size_t)28);
    ASSERT_STREQ(out, "qZk+NkcGgWq6PiVxeFDCbJzQ2J0=");
}

/* ═══════════════════════════════════════════════════════════════════
 * UTF-8 tests
 * ═══════════════════════════════════════════════════════════════════ */

UTEST(utf8, valid_ascii) {
    uint32_t state = KL_UTF8_ACCEPT;
    kl_utf8_validate(&state, (const uint8_t *)"Hello, World!", 13);
    ASSERT_EQ(state, (uint32_t)KL_UTF8_ACCEPT);
}

UTEST(utf8, valid_multibyte) {
    uint32_t state = KL_UTF8_ACCEPT;
    /* "日本語" in UTF-8 */
    const uint8_t data[] = {0xE6, 0x97, 0xA5, 0xE6, 0x9C, 0xAC,
                             0xE8, 0xAA, 0x9E};
    kl_utf8_validate(&state, data, sizeof(data));
    ASSERT_EQ(state, (uint32_t)KL_UTF8_ACCEPT);
}

UTEST(utf8, overlong_rejection) {
    uint32_t state = KL_UTF8_ACCEPT;
    /* Overlong encoding of '/' (0x2F): C0 AF */
    const uint8_t data[] = {0xC0, 0xAF};
    kl_utf8_validate(&state, data, sizeof(data));
    ASSERT_EQ(state, (uint32_t)KL_UTF8_REJECT);
}

UTEST(utf8, surrogate_rejection) {
    uint32_t state = KL_UTF8_ACCEPT;
    /* UTF-8 encoded surrogate U+D800: ED A0 80 */
    const uint8_t data[] = {0xED, 0xA0, 0x80};
    kl_utf8_validate(&state, data, sizeof(data));
    ASSERT_EQ(state, (uint32_t)KL_UTF8_REJECT);
}

/* ═══════════════════════════════════════════════════════════════════
 * Handshake tests
 * ═══════════════════════════════════════════════════════════════════ */

UTEST(handshake, accept_key_rfc_example) {
    /* RFC 6455 Section 4.2.2 example:
     * Key: "dGhlIHNhbXBsZSBub25jZQ=="
     * Accept: "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=" */
    const char *key = "dGhlIHNhbXBsZSBub25jZQ==";
    const char *magic = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";

    char concat[64];
    size_t key_len = strlen(key);
    memcpy(concat, key, key_len);
    memcpy(concat + key_len, magic, 36);

    uint8_t sha1_out[20];
    kl_sha1(concat, key_len + 36, sha1_out);

    char b64_out[32];
    size_t b64_len;
    kl_base64_encode(sha1_out, 20, b64_out, &b64_len);

    ASSERT_STREQ(b64_out, "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=");
}

/* ═══════════════════════════════════════════════════════════════════
 * Frame parser tests
 * ═══════════════════════════════════════════════════════════════════ */

/* Helper: build a masked client frame */
static size_t build_frame(uint8_t *buf, int fin, int opcode, int masked,
                          const uint8_t mask[4], const void *payload,
                          size_t payload_len) {
    size_t pos = 0;
    buf[pos++] = (uint8_t)((fin ? 0x80 : 0) | (opcode & 0x0F));

    uint8_t mask_bit = masked ? 0x80 : 0;
    if (payload_len < 126) {
        buf[pos++] = mask_bit | (uint8_t)payload_len;
    } else if (payload_len <= 65535) {
        buf[pos++] = mask_bit | 126;
        buf[pos++] = (uint8_t)(payload_len >> 8);
        buf[pos++] = (uint8_t)(payload_len);
    } else {
        buf[pos++] = mask_bit | 127;
        uint64_t plen = (uint64_t)payload_len;
        for (int i = 7; i >= 0; i--)
            buf[pos++] = (uint8_t)(plen >> (i * 8));
    }

    if (masked) {
        memcpy(buf + pos, mask, 4);
        pos += 4;
    }

    /* Copy and mask payload */
    const uint8_t *p = (const uint8_t *)payload;
    for (size_t i = 0; i < payload_len; i++) {
        if (masked)
            buf[pos++] = p[i] ^ mask[i & 3];
        else
            buf[pos++] = p[i];
    }

    return pos;
}

UTEST(frame, small_unmasked) {
    uint8_t buf[64];
    size_t flen = build_frame(buf, 1, 0x1, 0, NULL, (const uint8_t *)"hi", 2);

    KlWsFrameParser fp;
    kl_ws_frame_init(&fp);
    size_t consumed = 0;
    int rc = kl_ws_frame_parse(&fp, buf, flen, &consumed);

    ASSERT_EQ(rc, 1);
    ASSERT_EQ(consumed, flen);
    ASSERT_EQ(fp.fin, 1);
    ASSERT_EQ(fp.opcode, 0x1);
    ASSERT_EQ(fp.masked, 0);
    ASSERT_EQ(fp.payload_len, (size_t)2);
}

UTEST(frame, small_masked) {
    uint8_t mask[] = {0x37, 0xfa, 0x21, 0x3d};
    uint8_t buf[64];
    size_t flen = build_frame(buf, 1, 0x1, 1, mask, (const uint8_t *)"he", 2);

    KlWsFrameParser fp;
    kl_ws_frame_init(&fp);
    size_t consumed = 0;
    int rc = kl_ws_frame_parse(&fp, buf, flen, &consumed);

    ASSERT_EQ(rc, 1);
    ASSERT_EQ(fp.fin, 1);
    ASSERT_EQ(fp.opcode, 0x1);
    ASSERT_EQ(fp.masked, 1);
    ASSERT_EQ(fp.payload_len, (size_t)2);
    ASSERT_TRUE(memcmp(fp.mask_key, mask, 4) == 0);
}

UTEST(frame, medium_length_126) {
    /* 200-byte payload uses 16-bit length encoding */
    uint8_t payload[200];
    memset(payload, 'A', 200);
    uint8_t buf[256];
    size_t flen = build_frame(buf, 1, 0x2, 0, NULL, payload, 200);

    KlWsFrameParser fp;
    kl_ws_frame_init(&fp);
    size_t consumed = 0;
    int rc = kl_ws_frame_parse(&fp, buf, flen, &consumed);

    ASSERT_EQ(rc, 1);
    ASSERT_EQ(fp.payload_len, (size_t)200);
}

UTEST(frame, large_length_127) {
    /* Use 64-bit length encoding for a 70000-byte payload
     * (only parse header, don't actually build full payload) */
    uint8_t buf[14];
    buf[0] = 0x82;  /* FIN=1, opcode=binary */
    buf[1] = 127;   /* 64-bit length, no mask */
    uint64_t plen = 70000;
    for (int i = 0; i < 8; i++)
        buf[2 + i] = (uint8_t)(plen >> ((7 - i) * 8));

    KlWsFrameParser fp;
    kl_ws_frame_init(&fp);
    size_t consumed = 0;
    int rc = kl_ws_frame_parse(&fp, buf, 10, &consumed);

    /* Header parsed but payload not yet consumed; need more data */
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(fp.payload_len, (size_t)70000);
    ASSERT_EQ(fp.state, KL_WS_FRAME_PAYLOAD);
}

UTEST(frame, control_ping) {
    uint8_t buf[32];
    size_t flen = build_frame(buf, 1, 0x9, 0, NULL,
                              (const uint8_t *)"ping", 4);

    KlWsFrameParser fp;
    kl_ws_frame_init(&fp);
    size_t consumed = 0;
    int rc = kl_ws_frame_parse(&fp, buf, flen, &consumed);

    ASSERT_EQ(rc, 1);
    ASSERT_EQ(fp.opcode, 0x9);
    ASSERT_EQ(fp.payload_len, (size_t)4);
}

UTEST(frame, control_close) {
    /* Close frame with code 1000 and reason "Normal" */
    uint8_t payload[8];
    payload[0] = 0x03; payload[1] = 0xE8; /* 1000 */
    memcpy(payload + 2, "Normal", 6);

    uint8_t buf[32];
    size_t flen = build_frame(buf, 1, 0x8, 0, NULL, payload, 8);

    KlWsFrameParser fp;
    kl_ws_frame_init(&fp);
    size_t consumed = 0;
    int rc = kl_ws_frame_parse(&fp, buf, flen, &consumed);

    ASSERT_EQ(rc, 1);
    ASSERT_EQ(fp.opcode, 0x8);
    ASSERT_EQ(fp.payload_len, (size_t)8);
}

UTEST(frame, byte_at_a_time) {
    uint8_t mask[] = {0x12, 0x34, 0x56, 0x78};
    uint8_t buf[64];
    size_t flen = build_frame(buf, 1, 0x1, 1, mask,
                              (const uint8_t *)"hello", 5);

    KlWsFrameParser fp;
    kl_ws_frame_init(&fp);

    size_t total_consumed = 0;
    int rc = 0;
    for (size_t i = 0; i < flen && rc != 1; i++) {
        size_t consumed = 0;
        rc = kl_ws_frame_parse(&fp, buf + i, 1, &consumed);
        ASSERT_GE(rc, -1);
        total_consumed += consumed;
    }

    ASSERT_EQ(rc, 1);
    ASSERT_EQ(total_consumed, flen);
    ASSERT_EQ(fp.payload_len, (size_t)5);
}

UTEST(frame, split_header) {
    /* Feed header in two parts: first byte, then rest */
    uint8_t mask[] = {0xAA, 0xBB, 0xCC, 0xDD};
    uint8_t buf[64];
    size_t flen = build_frame(buf, 1, 0x1, 1, mask,
                              (const uint8_t *)"ab", 2);

    KlWsFrameParser fp;
    kl_ws_frame_init(&fp);

    /* Feed first byte */
    size_t consumed = 0;
    int rc = kl_ws_frame_parse(&fp, buf, 1, &consumed);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(consumed, (size_t)1);

    /* Feed rest */
    consumed = 0;
    rc = kl_ws_frame_parse(&fp, buf + 1, flen - 1, &consumed);
    ASSERT_EQ(rc, 1);
    ASSERT_EQ(consumed, flen - 1);
}

UTEST(frame, rsv_bits_rejection) {
    /* Frame with RSV1 set; must be rejected */
    uint8_t buf[4];
    buf[0] = 0xC1;  /* FIN=1, RSV1=1, opcode=text */
    buf[1] = 0x00;  /* no mask, 0 payload */

    KlWsFrameParser fp;
    kl_ws_frame_init(&fp);
    size_t consumed = 0;
    int rc = kl_ws_frame_parse(&fp, buf, 2, &consumed);

    ASSERT_EQ(rc, -1);
}

UTEST(frame, fragmented_control_rejection) {
    /* Control frame (ping) with FIN=0; must be rejected */
    uint8_t buf[4];
    buf[0] = 0x09;  /* FIN=0, opcode=ping */
    buf[1] = 0x00;

    KlWsFrameParser fp;
    kl_ws_frame_init(&fp);
    size_t consumed = 0;
    int rc = kl_ws_frame_parse(&fp, buf, 2, &consumed);

    ASSERT_EQ(rc, -1);
}

UTEST(frame, oversized_control_rejection) {
    /* Control frame with 126-byte payload; exceeds 125 max */
    uint8_t buf[4];
    buf[0] = 0x89;  /* FIN=1, opcode=ping */
    buf[1] = 126;   /* 16-bit length encoding → > 125 */
    buf[2] = 0x00;
    buf[3] = 0x80;  /* 128 bytes */

    KlWsFrameParser fp;
    kl_ws_frame_init(&fp);
    size_t consumed = 0;
    int rc = kl_ws_frame_parse(&fp, buf, 4, &consumed);

    ASSERT_EQ(rc, -1);
}

UTEST(frame, empty_frame) {
    /* Text frame with no payload */
    uint8_t buf[4];
    buf[0] = 0x81;  /* FIN=1, opcode=text */
    buf[1] = 0x00;  /* no mask, 0 bytes */

    KlWsFrameParser fp;
    kl_ws_frame_init(&fp);
    size_t consumed = 0;
    int rc = kl_ws_frame_parse(&fp, buf, 2, &consumed);

    ASSERT_EQ(rc, 1);
    ASSERT_EQ(fp.payload_len, (size_t)0);
}

/* ═══════════════════════════════════════════════════════════════════
 * Send frame tests (verify frame encoding)
 * ═══════════════════════════════════════════════════════════════════ */

/* We test frame encoding by parsing a server-encoded frame.
 * Server frames are unmasked (per RFC 6455 Section 5.1). */

UTEST(send, text_small) {
    /* Manually build what ws_send_frame would produce for "hi" */
    uint8_t expected[4] = {0x81, 0x02, 'h', 'i'};

    KlWsFrameParser fp;
    kl_ws_frame_init(&fp);
    size_t consumed = 0;
    int rc = kl_ws_frame_parse(&fp, expected, 4, &consumed);

    ASSERT_EQ(rc, 1);
    ASSERT_EQ(fp.opcode, 0x1);  /* text */
    ASSERT_EQ(fp.payload_len, (size_t)2);
    ASSERT_EQ(fp.masked, 0);
}

UTEST(send, binary) {
    uint8_t frame[6] = {0x82, 0x04, 0xDE, 0xAD, 0xBE, 0xEF};

    KlWsFrameParser fp;
    kl_ws_frame_init(&fp);
    size_t consumed = 0;
    int rc = kl_ws_frame_parse(&fp, frame, 6, &consumed);

    ASSERT_EQ(rc, 1);
    ASSERT_EQ(fp.opcode, 0x2);  /* binary */
    ASSERT_EQ(fp.payload_len, (size_t)4);
}

UTEST(send, ping) {
    uint8_t frame[6] = {0x89, 0x04, 'p', 'i', 'n', 'g'};

    KlWsFrameParser fp;
    kl_ws_frame_init(&fp);
    size_t consumed = 0;
    int rc = kl_ws_frame_parse(&fp, frame, 6, &consumed);

    ASSERT_EQ(rc, 1);
    ASSERT_EQ(fp.opcode, 0x9);  /* ping */
    ASSERT_EQ(fp.payload_len, (size_t)4);
}

UTEST(send, length_16bit) {
    /* Server frame with 200-byte payload: 2 header + 2 length + 200 data */
    uint8_t frame[204];
    frame[0] = 0x82;  /* FIN=1, binary */
    frame[1] = 126;
    frame[2] = 0;
    frame[3] = 200;
    memset(frame + 4, 0xAB, 200);

    KlWsFrameParser fp;
    kl_ws_frame_init(&fp);
    size_t consumed = 0;
    int rc = kl_ws_frame_parse(&fp, frame, 204, &consumed);

    ASSERT_EQ(rc, 1);
    ASSERT_EQ(fp.payload_len, (size_t)200);
}

UTEST(send, length_64bit) {
    /* Server frame header for > 65535-byte payload (64-bit length encoding) */
    uint8_t frame[10];
    frame[0] = 0x82;  /* FIN=1, binary */
    frame[1] = 127;   /* 64-bit length, no mask */
    uint64_t plen = 70000;
    for (int i = 0; i < 8; i++)
        frame[2 + i] = (uint8_t)(plen >> ((7 - i) * 8));

    KlWsFrameParser fp;
    kl_ws_frame_init(&fp);
    size_t consumed = 0;
    /* Only parse the header (no payload data provided) */
    int rc = kl_ws_frame_parse(&fp, frame, 10, &consumed);

    /* Header parsed, waiting for payload */
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(fp.payload_len, (size_t)70000);
    ASSERT_EQ(fp.masked, 0);  /* server frames unmasked */
}

UTEST(send, close_with_reason) {
    /* Close frame: code 1000 + reason "bye" */
    uint8_t frame[7];
    frame[0] = 0x88;  /* FIN=1, opcode=close */
    frame[1] = 5;     /* payload: 2 (code) + 3 (reason) */
    frame[2] = 0x03;  /* 1000 >> 8 */
    frame[3] = 0xE8;  /* 1000 & 0xFF */
    frame[4] = 'b'; frame[5] = 'y'; frame[6] = 'e';

    KlWsFrameParser fp;
    kl_ws_frame_init(&fp);
    size_t consumed = 0;
    int rc = kl_ws_frame_parse(&fp, frame, 7, &consumed);

    ASSERT_EQ(rc, 1);
    ASSERT_EQ(fp.opcode, 0x8);
    ASSERT_EQ(fp.payload_len, (size_t)5);
    ASSERT_EQ(fp.masked, 0);

    /* Extract code from payload */
    uint16_t code = (uint16_t)((frame[2] << 8) | frame[3]);
    ASSERT_EQ(code, (uint16_t)1000);
}

UTEST(send, close_empty_no_reason) {
    /* Close frame with code only (no reason string) */
    uint8_t frame[4];
    frame[0] = 0x88;  /* FIN=1, opcode=close */
    frame[1] = 2;     /* payload: just the 2-byte code */
    frame[2] = 0x03;  /* 1000 >> 8 */
    frame[3] = 0xE8;  /* 1000 & 0xFF */

    KlWsFrameParser fp;
    kl_ws_frame_init(&fp);
    size_t consumed = 0;
    int rc = kl_ws_frame_parse(&fp, frame, 4, &consumed);

    ASSERT_EQ(rc, 1);
    ASSERT_EQ(fp.opcode, 0x8);
    ASSERT_EQ(fp.payload_len, (size_t)2);
}

UTEST(send, frame_unmasked) {
    /* Verify server frames do NOT have mask bit set (RFC 6455 Section 5.1) */
    uint8_t frame[6] = {0x81, 0x04, 't', 'e', 's', 't'};

    KlWsFrameParser fp;
    kl_ws_frame_init(&fp);
    size_t consumed = 0;
    int rc = kl_ws_frame_parse(&fp, frame, 6, &consumed);

    ASSERT_EQ(rc, 1);
    ASSERT_EQ(fp.masked, 0);  /* server → client: MUST NOT mask */
    ASSERT_EQ(fp.opcode, 0x1);
    ASSERT_EQ(fp.payload_len, (size_t)4);
}

/* ═══════════════════════════════════════════════════════════════════
 * Config tests
 * ═══════════════════════════════════════════════════════════════════ */

UTEST(ws_config, defaults) {
    KlWsServerConfig cfg;
    kl_ws_server_config_init(&cfg);

    ASSERT_EQ(cfg.max_message_size, (size_t)0);
    ASSERT_EQ(cfg.max_frame_size, (size_t)0);
    ASSERT_EQ(cfg.close_timeout_ms, 0);
    ASSERT_TRUE(cfg.callbacks.on_open == NULL);
    ASSERT_TRUE(cfg.callbacks.on_message == NULL);
    ASSERT_TRUE(cfg.callbacks.on_close == NULL);
    ASSERT_TRUE(cfg.callbacks.on_ping == NULL);
    ASSERT_TRUE(cfg.user_data == NULL);
}

UTEST(ws_config, custom_limits) {
    KlWsServerConfig cfg;
    kl_ws_server_config_init(&cfg);
    cfg.max_message_size = 2048;
    cfg.max_frame_size = 512;
    cfg.close_timeout_ms = 3000;

    ASSERT_EQ(cfg.max_message_size, (size_t)2048);
    ASSERT_EQ(cfg.max_frame_size, (size_t)512);
    ASSERT_EQ(cfg.close_timeout_ms, 3000);
}

/* ═══════════════════════════════════════════════════════════════════
 * Fragmentation tests (using frame parser directly)
 * ═══════════════════════════════════════════════════════════════════ */

UTEST(fragment, two_part_message) {
    /* First fragment: opcode=text, fin=0, payload="hel" */
    uint8_t f1[16];
    size_t f1_len = build_frame(f1, 0, 0x1, 0, NULL,
                                (const uint8_t *)"hel", 3);

    /* Final fragment: opcode=continuation, fin=1, payload="lo" */
    uint8_t f2[16];
    size_t f2_len = build_frame(f2, 1, 0x0, 0, NULL,
                                (const uint8_t *)"lo", 2);

    /* Parse first fragment */
    KlWsFrameParser fp;
    kl_ws_frame_init(&fp);
    size_t consumed = 0;
    int rc = kl_ws_frame_parse(&fp, f1, f1_len, &consumed);
    ASSERT_EQ(rc, 1);
    ASSERT_EQ(fp.opcode, 0x1);
    ASSERT_EQ(fp.fin, 0);
    ASSERT_EQ(fp.payload_len, (size_t)3);

    /* Parse final fragment */
    kl_ws_frame_init(&fp);
    consumed = 0;
    rc = kl_ws_frame_parse(&fp, f2, f2_len, &consumed);
    ASSERT_EQ(rc, 1);
    ASSERT_EQ(fp.opcode, 0x0);
    ASSERT_EQ(fp.fin, 1);
    ASSERT_EQ(fp.payload_len, (size_t)2);
}

UTEST(fragment, three_part_message) {
    uint8_t f1[16], f2[16], f3[16];
    size_t f1_len = build_frame(f1, 0, 0x1, 0, NULL,
                                (const uint8_t *)"A", 1);
    size_t f2_len = build_frame(f2, 0, 0x0, 0, NULL,
                                (const uint8_t *)"B", 1);
    size_t f3_len = build_frame(f3, 1, 0x0, 0, NULL,
                                (const uint8_t *)"C", 1);

    KlWsFrameParser fp;

    kl_ws_frame_init(&fp);
    size_t consumed = 0;
    int rc = kl_ws_frame_parse(&fp, f1, f1_len, &consumed);
    ASSERT_EQ(rc, 1);
    ASSERT_EQ(fp.fin, 0);
    ASSERT_EQ(fp.opcode, 0x1);

    kl_ws_frame_init(&fp);
    consumed = 0;
    rc = kl_ws_frame_parse(&fp, f2, f2_len, &consumed);
    ASSERT_EQ(rc, 1);
    ASSERT_EQ(fp.fin, 0);
    ASSERT_EQ(fp.opcode, 0x0);

    kl_ws_frame_init(&fp);
    consumed = 0;
    rc = kl_ws_frame_parse(&fp, f3, f3_len, &consumed);
    ASSERT_EQ(rc, 1);
    ASSERT_EQ(fp.fin, 1);
    ASSERT_EQ(fp.opcode, 0x0);
}

UTEST(fragment, interleaved_ping) {
    /* Fragment 1 → Ping → Fragment 2 (final) */
    uint8_t f1[16], ping[16], f2[16];
    size_t f1_len = build_frame(f1, 0, 0x1, 0, NULL,
                                (const uint8_t *)"X", 1);
    size_t ping_len = build_frame(ping, 1, 0x9, 0, NULL,
                                  (const uint8_t *)"p", 1);
    size_t f2_len = build_frame(f2, 1, 0x0, 0, NULL,
                                (const uint8_t *)"Y", 1);

    KlWsFrameParser fp;

    /* Parse fragment 1 */
    kl_ws_frame_init(&fp);
    size_t consumed = 0;
    int rc = kl_ws_frame_parse(&fp, f1, f1_len, &consumed);
    ASSERT_EQ(rc, 1);
    ASSERT_EQ(fp.opcode, 0x1);
    ASSERT_EQ(fp.fin, 0);

    /* Parse interleaved ping */
    kl_ws_frame_init(&fp);
    consumed = 0;
    rc = kl_ws_frame_parse(&fp, ping, ping_len, &consumed);
    ASSERT_EQ(rc, 1);
    ASSERT_EQ(fp.opcode, 0x9);

    /* Parse final fragment */
    kl_ws_frame_init(&fp);
    consumed = 0;
    rc = kl_ws_frame_parse(&fp, f2, f2_len, &consumed);
    ASSERT_EQ(rc, 1);
    ASSERT_EQ(fp.opcode, 0x0);
    ASSERT_EQ(fp.fin, 1);
}

/* ═══════════════════════════════════════════════════════════════════
 * Close handshake tests
 * ═══════════════════════════════════════════════════════════════════ */

UTEST(close, frame_with_code_and_reason) {
    /* Build a close frame with code 1000 and reason "bye" */
    uint8_t payload[5] = {0x03, 0xE8, 'b', 'y', 'e'};
    uint8_t buf[16];
    size_t flen = build_frame(buf, 1, 0x8, 0, NULL, payload, 5);

    KlWsFrameParser fp;
    kl_ws_frame_init(&fp);
    size_t consumed = 0;
    int rc = kl_ws_frame_parse(&fp, buf, flen, &consumed);

    ASSERT_EQ(rc, 1);
    ASSERT_EQ(fp.opcode, 0x8);
    ASSERT_EQ(fp.fin, 1);
    ASSERT_EQ(fp.payload_len, (size_t)5);

    /* Verify code extraction */
    size_t payload_start = consumed - fp.payload_len;
    uint16_t code = (uint16_t)((buf[payload_start] << 8) |
                                buf[payload_start + 1]);
    ASSERT_EQ(code, (uint16_t)1000);
}

UTEST(close, empty_close_frame) {
    /* Close frame with no payload; valid per RFC */
    uint8_t buf[4];
    buf[0] = 0x88;  /* FIN=1, opcode=close */
    buf[1] = 0x00;

    KlWsFrameParser fp;
    kl_ws_frame_init(&fp);
    size_t consumed = 0;
    int rc = kl_ws_frame_parse(&fp, buf, 2, &consumed);

    ASSERT_EQ(rc, 1);
    ASSERT_EQ(fp.opcode, 0x8);
    ASSERT_EQ(fp.payload_len, (size_t)0);
}

UTEST(close, close_timeout_check) {
    KlWsServerConfig cfg;
    kl_ws_server_config_init(&cfg);
    cfg.close_timeout_ms = 100;

    KlWsServerConn ws;
    memset(&ws, 0, sizeof(ws));
    ws.config = &cfg;
    ws.close_sent = 1;
    ws.close_received = 0;
    ws.close_deadline_ms = 1000;

    /* Create a minimal KlHttpConn to test kl_internal_ws_server_check_close_timeout */
    KlHttpConn conn;
    memset(&conn, 0, sizeof(conn));
    conn.ws = &ws;

    /* Before deadline */
    ASSERT_EQ(kl_internal_ws_server_check_close_timeout(&conn, 999), 0);

    /* At deadline */
    ASSERT_EQ(kl_internal_ws_server_check_close_timeout(&conn, 1000), 1);

    /* After deadline */
    ASSERT_EQ(kl_internal_ws_server_check_close_timeout(&conn, 1001), 1);

    /* Not timed out if close was received */
    ws.close_received = 1;
    ASSERT_EQ(kl_internal_ws_server_check_close_timeout(&conn, 2000), 0);
}

/* ═══════════════════════════════════════════════════════════════════
 * WsConn cleanup tests
 * ═══════════════════════════════════════════════════════════════════ */

static int cleanup_on_close_called;
static uint16_t cleanup_on_close_code;

static void test_on_close(KlWsServerConn *ws, uint16_t code,
                           const char *reason, size_t reason_len,
                           void *user_data) {
    (void)ws; (void)reason; (void)reason_len; (void)user_data;
    cleanup_on_close_called = 1;
    cleanup_on_close_code = code;
}

UTEST(cleanup, abnormal_closure_calls_on_close) {
    KlAllocator alloc = kl_allocator_default();

    KlWsServerConfig cfg;
    kl_ws_server_config_init(&cfg);
    cfg.callbacks.on_close = test_on_close;

    KlWsServerConn *ws = kl_malloc(&alloc, sizeof(KlWsServerConn));
    memset(ws, 0, sizeof(*ws));
    ws->config = &cfg;
    ws->alloc = &alloc;
    ws->close_received = 0;

    KlHttpConn conn;
    memset(&conn, 0, sizeof(conn));
    conn.stream.fd = -1;
    conn.stream.alloc = &alloc;
    conn.ws = ws;

    cleanup_on_close_called = 0;
    cleanup_on_close_code = 0;

    kl_internal_ws_server_cleanup(&conn);

    ASSERT_EQ(cleanup_on_close_called, 1);
    ASSERT_EQ(cleanup_on_close_code, (uint16_t)1006);
    ASSERT_TRUE(conn.ws == NULL);
}

UTEST(cleanup, no_callback_if_close_received) {
    KlAllocator alloc = kl_allocator_default();

    KlWsServerConfig cfg;
    kl_ws_server_config_init(&cfg);
    cfg.callbacks.on_close = test_on_close;

    KlWsServerConn *ws = kl_malloc(&alloc, sizeof(KlWsServerConn));
    memset(ws, 0, sizeof(*ws));
    ws->config = &cfg;
    ws->alloc = &alloc;
    ws->close_received = 1;  /* Already received close */

    KlHttpConn conn;
    memset(&conn, 0, sizeof(conn));
    conn.stream.fd = -1;
    conn.stream.alloc = &alloc;
    conn.ws = ws;

    cleanup_on_close_called = 0;
    kl_internal_ws_server_cleanup(&conn);

    ASSERT_EQ(cleanup_on_close_called, 0);
    ASSERT_TRUE(conn.ws == NULL);
}

/* ═══════════════════════════════════════════════════════════════════
 * Auto-ping tests
 * ═══════════════════════════════════════════════════════════════════ */

UTEST(auto_ping, disabled_by_default) {
    KlWsServerConfig cfg;
    kl_ws_server_config_init(&cfg);
    ASSERT_EQ(cfg.ping_interval_ms, 0);

    /* A conn with default config should have next_ping_ms = 0 */
    KlWsServerConn ws;
    memset(&ws, 0, sizeof(ws));
    ws.config = &cfg;
    /* next_ping_ms is zero from memset → auto-ping disabled */
    ASSERT_EQ(ws.next_ping_ms, (uint64_t)0);
}

UTEST(auto_ping, sends_ping) {
    /* Use socketpair so we can read the ping frame back */
    int fds[2];
    int rc = kl_test_socketpair(fds);
    ASSERT_EQ(rc, 0);

    KlAllocator alloc = kl_allocator_default();
    KlWsServerConfig cfg;
    kl_ws_server_config_init(&cfg);
    cfg.ping_interval_ms = 100;

    KlWsServerConn *ws = kl_malloc(&alloc, sizeof(KlWsServerConn));
    memset(ws, 0, sizeof(*ws));
    ws->config = &cfg;
    ws->alloc = &alloc;
    ws->next_ping_ms = 1000;  /* deadline at t=1000 */

    KlHttpConn conn;
    memset(&conn, 0, sizeof(conn));
    conn.stream.fd = fds[0];
    conn.stream.alloc = &alloc;
    conn.ws = ws;
    ws->conn = &conn;

    /* Before deadline → no ping */
    ASSERT_EQ(kl_internal_ws_server_auto_ping(&conn, 999, 30000), 0);

    /* At deadline → sends ping */
    ASSERT_EQ(kl_internal_ws_server_auto_ping(&conn, 1000, 30000), 1);

    /* Read the ping frame from the other end */
    uint8_t buf[16];
    kl_ssize_t nr = kl_test_sockread(fds[1], buf, sizeof(buf));
    ASSERT_EQ(nr, 2);  /* empty ping: 2-byte header */
    ASSERT_EQ(buf[0], 0x89);  /* FIN=1, opcode=ping */
    ASSERT_EQ(buf[1], 0x00);  /* no mask, 0 payload */

    kl_test_closesock(fds[0]);
    kl_test_closesock(fds[1]);
    kl_free(&alloc, ws, sizeof(KlWsServerConn));
}

UTEST(auto_ping, reschedules) {
    KlAllocator alloc = kl_allocator_default();
    KlWsServerConfig cfg;
    kl_ws_server_config_init(&cfg);
    cfg.ping_interval_ms = 200;

    int fds[2];
    ASSERT_EQ(kl_test_socketpair(fds), 0);

    KlWsServerConn *ws = kl_malloc(&alloc, sizeof(KlWsServerConn));
    memset(ws, 0, sizeof(*ws));
    ws->config = &cfg;
    ws->alloc = &alloc;
    ws->next_ping_ms = 1000;

    KlHttpConn conn;
    memset(&conn, 0, sizeof(conn));
    conn.stream.fd = fds[0];
    conn.stream.alloc = &alloc;
    conn.ws = ws;
    ws->conn = &conn;

    kl_internal_ws_server_auto_ping(&conn, 1000, 30000);
    /* next_ping_ms should advance by interval */
    ASSERT_EQ(ws->next_ping_ms, (uint64_t)1200);

    /* Drain the frame */
    uint8_t drain[16];
    kl_test_sockread(fds[1], drain, sizeof(drain));

    kl_test_closesock(fds[0]);
    kl_test_closesock(fds[1]);
    kl_free(&alloc, ws, sizeof(KlWsServerConn));
}

UTEST(auto_ping, skips_closing) {
    KlWsServerConfig cfg;
    kl_ws_server_config_init(&cfg);
    cfg.ping_interval_ms = 100;

    KlWsServerConn ws;
    memset(&ws, 0, sizeof(ws));
    ws.config = &cfg;
    ws.next_ping_ms = 1000;
    ws.close_sent = 1;

    KlHttpConn conn;
    memset(&conn, 0, sizeof(conn));
    conn.ws = &ws;

    ASSERT_EQ(kl_internal_ws_server_auto_ping(&conn, 2000, 30000), 0);
}

UTEST(auto_ping, not_before_deadline) {
    KlWsServerConfig cfg;
    kl_ws_server_config_init(&cfg);
    cfg.ping_interval_ms = 100;

    KlWsServerConn ws;
    memset(&ws, 0, sizeof(ws));
    ws.config = &cfg;
    ws.next_ping_ms = 1000;

    KlHttpConn conn;
    memset(&conn, 0, sizeof(conn));
    conn.ws = &ws;

    ASSERT_EQ(kl_internal_ws_server_auto_ping(&conn, 500, 30000), 0);
}

/* Read from fd until `want` bytes arrived or nothing more comes within 200 ms. */
static size_t read_upto(int fd, uint8_t *buf, size_t cap, size_t want) {
    size_t got = 0;
    while (got < want && got < cap && kl_test_poll1(fd, 0, 200) > 0) {
        long n = kl_test_sockread(fd, buf + got, cap - got);
        if (n <= 0) break;
        got += (size_t)n;
    }
    return got;
}

/* A peer that sends nothing for a whole ping interval after a ping is gone (a dead peer behind a
 * NAT never answers, and never resets the connection): the connection fails with Close 1001 and is
 * due for closing at once. It used to be pinged forever, holding its slot. */
UTEST(auto_ping, unanswered_ping_fails_the_connection) {
    int fds[2];
    ASSERT_EQ(kl_test_socketpair(fds), 0);
    KlAllocator alloc = kl_allocator_default();
    KlWsServerConfig cfg;
    kl_ws_server_config_init(&cfg);
    cfg.ping_interval_ms = 100;

    KlWsServerConn *ws = kl_malloc(&alloc, sizeof(KlWsServerConn));
    memset(ws, 0, sizeof(*ws));
    ws->config = &cfg;
    ws->alloc = &alloc;
    ws->next_ping_ms = 1000;
    kl_ws_frame_init(&ws->frame);
    KlHttpConn conn;
    memset(&conn, 0, sizeof(conn));
    conn.stream.fd = fds[0];
    conn.stream.alloc = &alloc;
    conn.ws = ws;
    ws->conn = &conn;

    int pinged    = kl_internal_ws_server_auto_ping(&conn, 1000, 30000);   /* the ping */
    int early     = kl_internal_ws_server_auto_ping(&conn, 1050, 30000);   /* inside the interval: nothing */
    int open_mid  = !ws->close_sent;
    (void)kl_internal_ws_server_auto_ping(&conn, 1100, 30000);             /* a whole interval, nothing received */
    int closing   = ws->close_sent;
    int due       = kl_internal_ws_server_check_close_timeout(&conn, 1100);

    uint8_t buf[64];
    size_t got = read_upto(fds[1], buf, sizeof buf, 6);    /* PING (2) + CLOSE 1001 (4) */

    kl_test_closesock(fds[0]);
    kl_test_closesock(fds[1]);
    kl_free(&alloc, ws, sizeof(KlWsServerConn));

    ASSERT_EQ(pinged, 1);
    ASSERT_EQ(early, 0);
    ASSERT_EQ(open_mid, 1);
    ASSERT_EQ(closing, 1);                 /* was 0: a second ping, and the slot held forever */
    ASSERT_EQ(due, 1);
    ASSERT_EQ(got, (size_t)6);
    ASSERT_EQ(buf[0], 0x89);               /* PING */
    ASSERT_EQ(buf[2], 0x88);               /* CLOSE */
    ASSERT_EQ(buf[3], 0x02);
    ASSERT_EQ((((unsigned)buf[4] << 8) | buf[5]), 1001u);
}

/* Any frame from the peer after a ping (a PONG here) shows it is alive: the next ping goes out as
 * usual and the connection stays open. */
UTEST(auto_ping, a_frame_after_the_ping_keeps_the_connection) {
    int fds[2];
    ASSERT_EQ(kl_test_socketpair(fds), 0);
    KlAllocator alloc = kl_allocator_default();
    KlWsServerConfig cfg;
    kl_ws_server_config_init(&cfg);
    cfg.ping_interval_ms = 100;

    KlWsServerConn *ws = kl_malloc(&alloc, sizeof(KlWsServerConn));
    memset(ws, 0, sizeof(*ws));
    ws->config = &cfg;
    ws->alloc = &alloc;
    ws->next_ping_ms = 1000;
    kl_ws_frame_init(&ws->frame);
    KlHttpConn conn;
    memset(&conn, 0, sizeof(conn));
    conn.stream.fd = fds[0];
    conn.stream.alloc = &alloc;
    conn.ws = ws;
    ws->conn = &conn;

    static const uint8_t mask[4] = {0x11, 0x22, 0x33, 0x44};
    uint8_t pong[16];
    int r1 = kl_internal_ws_server_auto_ping(&conn, 1000, 30000);
    size_t fl = build_frame(pong, 1, 0xA, 1, mask, NULL, 0);
    int st = kl_internal_ws_server_on_readable_data(&conn, pong, fl);
    int r2 = kl_internal_ws_server_auto_ping(&conn, 1100, 30000);          /* answered: the next ping */
    int open_after = !ws->close_sent;

    uint8_t buf[16];
    size_t got = read_upto(fds[1], buf, sizeof buf, 4);    /* two PINGs */

    kl_test_closesock(fds[0]);
    kl_test_closesock(fds[1]);
    kl_free(&alloc, ws, sizeof(KlWsServerConn));

    ASSERT_EQ(r1, 1);
    ASSERT_EQ(st, KL_HTTP_CONN_WEBSOCKET);
    ASSERT_EQ(r2, 1);
    ASSERT_EQ(open_after, 1);
    ASSERT_EQ(got, (size_t)4);
    ASSERT_EQ(buf[0], 0x89);
    ASSERT_EQ(buf[2], 0x89);
}

/* ═══════════════════════════════════════════════════════════════════
 * Auto-pong under backpressure
 * ═══════════════════════════════════════════════════════════════════ */

static int     g_wb_block;
static uint8_t g_wb_cap[4096];
static size_t  g_wb_len;
static kl_ssize_t blockable_writer(const char *data, size_t len, void *ctx) {
    (void)ctx;
    if (g_wb_block) return 0;                              /* would block */
    size_t room = sizeof g_wb_cap - g_wb_len;
    memcpy(g_wb_cap + g_wb_len, data, len < room ? len : room);
    g_wb_len += len < room ? len : room;
    return (kl_ssize_t)len;
}

/* A client that sends pings and never reads: with an unlimited drain, each ping queued another
 * PONG behind the ones the socket would not take, so the server buffered without bound. While its
 * output is backed up only the latest ping is answered (RFC 6455 5.5.3), once the output drains. */
UTEST(auto_pong, pings_while_output_is_backed_up_queue_one_pong) {
    KlAllocator alloc = kl_allocator_default();
    KlWsServerConfig cfg;
    kl_ws_server_config_init(&cfg);

    KlWsServerConn *ws = kl_malloc(&alloc, sizeof(KlWsServerConn));
    memset(ws, 0, sizeof(*ws));
    ws->config = &cfg;
    ws->alloc = &alloc;
    kl_ws_frame_init(&ws->frame);
    KlHttpConn conn;
    memset(&conn, 0, sizeof(conn));
    conn.stream.fd = -1;
    conn.stream.alloc = &alloc;
    conn.ws = ws;
    ws->conn = &conn;
    kl_drain_init(&ws->drain, blockable_writer, NULL, &alloc);   /* max_size 0: unlimited */
    ws->drain_enabled = 1;

    g_wb_block = 1;
    g_wb_len = 0;
    static const uint8_t mask[4] = {0xA1, 0xB2, 0xC3, 0xD4};
    int all_open = 1;
    for (int i = 0; i < 1000; i++) {
        uint8_t payload[100];
        memset(payload, 'p', sizeof payload);
        payload[0] = (uint8_t)(i >> 8);
        payload[1] = (uint8_t)i;
        uint8_t frame[128];
        size_t fl = build_frame(frame, 1, 0x9, 1, mask, payload, sizeof payload);
        if (kl_internal_ws_server_on_readable_data(&conn, frame, fl) != KL_HTTP_CONN_WEBSOCKET) all_open = 0;
    }
    size_t buffered = ws->drain.buf_len;

    g_wb_block = 0;                                        /* the client reads again */
    int st = kl_internal_ws_server_on_writable(&conn);
    int pending = kl_internal_ws_server_drain_pending(&conn);
    size_t out = g_wb_len;

    kl_drain_free(&ws->drain);
    kl_free(&alloc, ws, sizeof(KlWsServerConn));

    ASSERT_EQ(all_open, 1);
    ASSERT_LE(buffered, (size_t)(2 + 125));                /* was 102000: a PONG per ping */
    ASSERT_EQ(st, KL_HTTP_CONN_WEBSOCKET);
    ASSERT_EQ(pending, 0);
    ASSERT_EQ(out, (size_t)(2 * 102));                     /* the first PONG, then the latest */
    ASSERT_EQ(g_wb_cap[0], 0x8A);
    ASSERT_EQ(g_wb_cap[2], 0);
    ASSERT_EQ(g_wb_cap[3], 0);                             /* answers ping 0 */
    ASSERT_EQ(g_wb_cap[102], 0x8A);
    ASSERT_EQ(g_wb_cap[103], 100);
    ASSERT_EQ((((unsigned)g_wb_cap[104] << 8) | g_wb_cap[105]), 999u);   /* answers the latest */
}

/* A peer taking a backlog of frames is alive even if nothing it sent has been read: on a completion
 * loop no receive is posted while the connection's output is queued, so its PONG cannot arrive
 * until the backlog is out. No PING is queued behind the backlog: the interval stands in for one,
 * and bytes a posted send moved since then count as the answer, so the connection stays open. A
 * backlog that stops moving for the stall bound is still reaped. */
UTEST(auto_ping, send_progress_after_the_ping_keeps_the_connection) {
    int fds[2];
    ASSERT_EQ(kl_test_socketpair(fds), 0);
    KlAllocator alloc = kl_allocator_default();
    KlWsServerConfig cfg;
    kl_ws_server_config_init(&cfg);
    cfg.ping_interval_ms = 100;

    KlWsServerConn *ws = kl_malloc(&alloc, sizeof(KlWsServerConn));
    memset(ws, 0, sizeof(*ws));
    ws->config = &cfg;
    ws->alloc = &alloc;
    ws->next_ping_ms = 1000;
    kl_ws_frame_init(&ws->frame);
    KlHttpConn conn;
    memset(&conn, 0, sizeof(conn));
    conn.stream.fd = fds[0];
    conn.stream.alloc = &alloc;
    conn.stream.send_progress = 5000;                      /* a backlog was already moving */
    conn.comp_tlsq_inflight = 1;                           /* ...and is still going out */
    conn.ws = ws;
    ws->conn = &conn;

    (void)kl_internal_ws_server_auto_ping(&conn, 1000, 1000);      /* the interval waits behind it */
    int watching = ws->ping_unanswered && ws->ping_behind;
    conn.stream.send_progress += 64 * 1024;                /* the backlog keeps going out */
    (void)kl_internal_ws_server_auto_ping(&conn, 1100, 1000);      /* nothing read: progress answers it */
    int open_mid = !ws->close_sent;
    /* No progress since then: the peer may still be reading what the kernel holds, so the
     * backlog gets the stall bound (the server's read timeout) before the peer is taken for dead. */
    (void)kl_internal_ws_server_auto_ping(&conn, 1200, 1000);
    int open_stalled = !ws->close_sent;
    (void)kl_internal_ws_server_auto_ping(&conn, 2200, 1000);      /* stalled for the whole bound: gone */
    int closing = ws->close_sent;

    uint8_t buf[16];
    size_t got = read_upto(fds[1], buf, sizeof buf, 8);    /* CLOSE 1001 only */

    kl_test_closesock(fds[0]);
    kl_test_closesock(fds[1]);
    kl_free(&alloc, ws, sizeof(KlWsServerConn));

    ASSERT_EQ(watching, 1);
    ASSERT_EQ(open_mid, 1);
    ASSERT_EQ(open_stalled, 1);                            /* inside the stall bound: still open */
    ASSERT_EQ(closing, 1);                                 /* a send that stopped is still reaped */
    ASSERT_EQ(got, (size_t)4);                             /* was 8: a PING queued each interval */
    ASSERT_EQ(buf[0], 0x88);
    ASSERT_EQ((((unsigned)buf[2] << 8) | buf[3]), 1001u);
}

/* On a completion loop a WebSocket without the drain has its output refused once 1 MiB of it is
 * unposted. A PING written into that full queue failed its send, and the failed send closed a slow
 * but live peer at once, before the stall bound ever applied. No PING goes behind pending output:
 * the connection stays open while the backlog moves, and is reaped only after it stalls.
 * Completion-only: the KEEL_NO_COMPLETION build stubs the completion queue to abort. */
#ifndef KEEL_NO_COMPLETION
UTEST(auto_ping, no_ping_into_a_full_completion_queue) {
    KlAllocator alloc = kl_allocator_default();
    KlWsServerConfig cfg;
    kl_ws_server_config_init(&cfg);
    cfg.ping_interval_ms = 100;

    KlWsServerConn *ws = kl_malloc(&alloc, sizeof(KlWsServerConn));
    memset(ws, 0, sizeof(*ws));
    ws->config = &cfg;
    ws->alloc = &alloc;
    ws->next_ping_ms = 1000;
    kl_ws_frame_init(&ws->frame);
    KlHttpConn conn;
    memset(&conn, 0, sizeof(conn));
    conn.stream.fd = -1;
    conn.stream.alloc = &alloc;
    conn.comp_driven = 1;
    conn.state = KL_HTTP_CONN_WEBSOCKET;
    const size_t posted = 64 * 1024, unposted = (size_t)1 << 20;   /* at the queue's cap */
    conn.comp_tlsq = kl_malloc(&alloc, posted + unposted);
    ASSERT_TRUE(conn.comp_tlsq != NULL);
    conn.comp_tlsq_cap = conn.comp_tlsq_len = posted + unposted;
    conn.comp_tlsq_head = 0;                               /* the posted send stays at the front */
    conn.comp_tlsq_inflight = 1;                           /* one send posted, the rest waiting */
    conn.comp_tlsq_inflight_len = posted;
    conn.ws = ws;
    ws->conn = &conn;

    (void)kl_internal_ws_server_auto_ping(&conn, 1000, 1000);
    int open_first = !ws->close_sent;                      /* was 0: the PING's send failed */
    conn.stream.send_progress += posted;                   /* the peer is reading, slowly */
    (void)kl_internal_ws_server_auto_ping(&conn, 1100, 1000);
    int open_moving = !ws->close_sent;
    (void)kl_internal_ws_server_auto_ping(&conn, 1200, 1000);      /* stalled, inside the bound */
    int open_stalled = !ws->close_sent;
    (void)kl_internal_ws_server_auto_ping(&conn, 2200, 1000);      /* stalled for the whole bound */
    int closing = ws->close_sent;
    size_t queued = conn.comp_tlsq_len;

    kl_free(&alloc, conn.comp_tlsq, conn.comp_tlsq_cap);
    kl_free(&alloc, ws, sizeof(KlWsServerConn));

    ASSERT_EQ(open_first, 1);
    ASSERT_EQ(open_moving, 1);
    ASSERT_EQ(open_stalled, 1);
    ASSERT_EQ(closing, 1);
    ASSERT_EQ(queued, posted + unposted);                  /* nothing was appended to it */
}
#endif /* !KEEL_NO_COMPLETION */

/* The ping's own send is not an answer: with nothing queued ahead of it, the ping goes straight out
 * (a completion engine counts its bytes as moved) and a peer that never answers is still failed. */
UTEST(auto_ping, the_pings_own_send_is_not_an_answer) {
    int fds[2];
    ASSERT_EQ(kl_test_socketpair(fds), 0);
    KlAllocator alloc = kl_allocator_default();
    KlWsServerConfig cfg;
    kl_ws_server_config_init(&cfg);
    cfg.ping_interval_ms = 100;

    KlWsServerConn *ws = kl_malloc(&alloc, sizeof(KlWsServerConn));
    memset(ws, 0, sizeof(*ws));
    ws->config = &cfg;
    ws->alloc = &alloc;
    ws->next_ping_ms = 1000;
    kl_ws_frame_init(&ws->frame);
    KlHttpConn conn;
    memset(&conn, 0, sizeof(conn));
    conn.stream.fd = fds[0];
    conn.stream.alloc = &alloc;
    conn.ws = ws;
    ws->conn = &conn;

    int r1 = kl_internal_ws_server_auto_ping(&conn, 1000, 30000);          /* nothing queued: the ping goes out */
    conn.stream.send_progress += 2;                        /* its own two bytes */
    int r2 = kl_internal_ws_server_auto_ping(&conn, 1100, 30000);
    int closing = ws->close_sent;

    kl_test_closesock(fds[0]);
    kl_test_closesock(fds[1]);
    kl_free(&alloc, ws, sizeof(KlWsServerConn));

    ASSERT_EQ(r1, 1);
    ASSERT_EQ(r2, 0);
    ASSERT_EQ(closing, 1);
}

/* The same on a readiness loop with the drain on: no PING is buffered behind the backlog, and the
 * drain moving bytes onto the socket shows the peer is reading. Once the output is out, a real PING
 * goes out, and only bytes received answer it. */
UTEST(auto_ping, drain_progress_after_the_ping_keeps_the_connection) {
    KlAllocator alloc = kl_allocator_default();
    KlWsServerConfig cfg;
    kl_ws_server_config_init(&cfg);
    cfg.ping_interval_ms = 100;

    KlWsServerConn *ws = kl_malloc(&alloc, sizeof(KlWsServerConn));
    memset(ws, 0, sizeof(*ws));
    ws->config = &cfg;
    ws->alloc = &alloc;
    ws->next_ping_ms = 1000;
    kl_ws_frame_init(&ws->frame);
    KlHttpConn conn;
    memset(&conn, 0, sizeof(conn));
    conn.stream.fd = -1;
    conn.stream.alloc = &alloc;
    conn.ws = ws;
    ws->conn = &conn;
    kl_drain_init(&ws->drain, blockable_writer, NULL, &alloc);
    ws->drain_enabled = 1;

    g_wb_block = 1;
    g_wb_len = 0;
    char backlog[1000];
    memset(backlog, 'b', sizeof backlog);
    int sent = kl_ws_server_send_binary(ws, backlog, sizeof backlog);   /* buffered */
    (void)kl_internal_ws_server_auto_ping(&conn, 1000, 30000);     /* behind it: no PING queued */
    size_t held = ws->drain.buf_len;
    g_wb_block = 0;                                        /* the peer reads: the drain moves */
    int st = kl_internal_ws_server_on_writable(&conn);
    size_t out_backlog = g_wb_len;
    int r2 = kl_internal_ws_server_auto_ping(&conn, 1100, 30000);  /* answered; nothing pending: a PING */
    int open_after = !ws->close_sent;
    size_t out_ping = g_wb_len;
    (void)kl_internal_ws_server_auto_ping(&conn, 1200, 30000);     /* that PING's own send is no answer */
    int closing = ws->close_sent;

    kl_drain_free(&ws->drain);
    kl_free(&alloc, ws, sizeof(KlWsServerConn));

    ASSERT_EQ(sent, 0);
    ASSERT_EQ(held, (size_t)(4 + 1000));                   /* was 1006: a PING behind the frame */
    ASSERT_EQ(st, KL_HTTP_CONN_WEBSOCKET);
    ASSERT_EQ(out_backlog, (size_t)(4 + 1000));
    ASSERT_EQ(r2, 1);
    ASSERT_EQ(open_after, 1);
    ASSERT_EQ(out_ping, (size_t)(4 + 1000 + 2));
    ASSERT_EQ(g_wb_cap[4 + 1000], 0x89);
    ASSERT_EQ(closing, 1);
}

/* Auto-ping over a drained readiness connection, driven one interval at a time on a test clock.
 * The server has a frame buffered that the socket would not take. Before every check after the
 * first, the peer sends an empty masked PING if `sends`, and if `reads` it takes what the drain
 * holds (a slow reader) while the server queues one more frame, so output is backed up at every
 * check. Returns when the server failed the connection (0 = still open at `until`). */
typedef struct {
    int state_ok;                                          /* every feed left it a WebSocket */
    int pong_owed;                                         /* at the end */
    size_t held;                                           /* drain bytes at the end */
} StallOut;

static uint64_t stall_run(int sends, int reads, uint64_t until, uint64_t stall_ms, StallOut *out) {
    KlAllocator alloc = kl_allocator_default();
    KlWsServerConfig cfg;
    kl_ws_server_config_init(&cfg);
    cfg.ping_interval_ms = 100;

    out->state_ok = 0;
    out->pong_owed = 0;
    out->held = 0;
    KlWsServerConn *ws = kl_malloc(&alloc, sizeof(KlWsServerConn));
    if (!ws) return 0;                                     /* state_ok 0 fails the caller */
    memset(ws, 0, sizeof(*ws));
    ws->config = &cfg;
    ws->alloc = &alloc;
    ws->next_ping_ms = 1000;
    kl_ws_frame_init(&ws->frame);
    KlHttpConn conn;
    memset(&conn, 0, sizeof(conn));
    conn.stream.fd = -1;
    conn.stream.alloc = &alloc;
    conn.ws = ws;
    ws->conn = &conn;
    kl_drain_init(&ws->drain, blockable_writer, NULL, &alloc);
    ws->drain_enabled = 1;

    g_wb_block = 1;
    g_wb_len = 0;
    char frame[200];
    memset(frame, 'b', sizeof frame);
    (void)kl_ws_server_send_binary(ws, frame, sizeof frame);       /* buffered: not taken */
    static const uint8_t ping[6] = {0x89, 0x80, 1, 2, 3, 4};      /* masked, empty PING */

    out->state_ok = 1;
    uint64_t closed_at = 0;
    for (uint64_t t = 1000; t <= until && !closed_at; t += 100) {
        if (sends && t > 1000 &&
            kl_internal_ws_server_on_readable_data(&conn, (uint8_t *)ping, sizeof ping)
                != KL_HTTP_CONN_WEBSOCKET)
            out->state_ok = 0;
        if (reads && t > 1000) {
            g_wb_block = 0;
            g_wb_len = 0;
            if (kl_internal_ws_server_on_writable(&conn) != KL_HTTP_CONN_WEBSOCKET) out->state_ok = 0;
            g_wb_block = 1;
            (void)kl_ws_server_send_binary(ws, frame, sizeof frame);
        }
        (void)kl_internal_ws_server_auto_ping(&conn, t, stall_ms);
        if (ws->close_sent) closed_at = t;
    }
    out->pong_owed = ws->pong_owed;
    out->held = ws->drain.buf_len;
    kl_drain_free(&ws->drain);
    kl_free(&alloc, ws, sizeof(KlWsServerConn));
    return closed_at;
}

/* A peer that stopped reading but sends a PING every interval: on a readiness loop READ stays
 * armed while the drain holds output, so its frames keep arriving. Inbound bytes do not answer an
 * interval that began behind a backlog: the connection fails once the backlog has stood still for
 * the stall bound, exactly as when the peer is silent and as on a completion loop. */
UTEST(auto_ping, inbound_frames_do_not_answer_a_stalled_backlog) {
    StallOut quiet, talking;
    uint64_t silent_at = stall_run(0, 0, 200000, 1000, &quiet);
    uint64_t sending_at = stall_run(1, 0, 200000, 1000, &talking);

    ASSERT_EQ(silent_at, (uint64_t)2000);                  /* behind at 1000, stalled 1000 ms */
    ASSERT_EQ(sending_at, silent_at);                      /* its PINGs do not keep it open */
    ASSERT_EQ(talking.state_ok, 1);
    ASSERT_EQ(talking.pong_owed, 1);                       /* its PINGs coalesced into one PONG owed */
    ASSERT_EQ(talking.held, (size_t)(4 + 200 + 4));        /* the frame, then the CLOSE 1001 */
}

/* An interval that began with nothing waiting sent a PING, and any bytes from the peer answer it,
 * even when output has backed up since: the gate is how the interval began (ping_behind), not
 * whether output is waiting when the bytes arrive. The next check finds the connection open and
 * begins the next interval behind the backlog. */
UTEST(auto_ping, a_pong_while_backed_up_answers_a_sent_ping) {
    KlAllocator alloc = kl_allocator_default();
    KlWsServerConfig cfg;
    kl_ws_server_config_init(&cfg);
    cfg.ping_interval_ms = 100;

    KlWsServerConn *ws = kl_malloc(&alloc, sizeof(KlWsServerConn));
    ASSERT_TRUE(ws != NULL);
    memset(ws, 0, sizeof(*ws));
    ws->config = &cfg;
    ws->alloc = &alloc;
    ws->next_ping_ms = 1000;
    kl_ws_frame_init(&ws->frame);
    KlHttpConn conn;
    memset(&conn, 0, sizeof(conn));
    conn.stream.fd = -1;
    conn.stream.alloc = &alloc;
    conn.ws = ws;
    ws->conn = &conn;
    kl_drain_init(&ws->drain, blockable_writer, NULL, &alloc);
    ws->drain_enabled = 1;

    g_wb_block = 0;
    g_wb_len = 0;
    int r1 = kl_internal_ws_server_auto_ping(&conn, 1000, 30000);  /* nothing waiting: a PING */
    g_wb_block = 1;
    char frame[200];
    memset(frame, 'b', sizeof frame);
    (void)kl_ws_server_send_binary(ws, frame, sizeof frame);       /* output backs up */
    static const uint8_t pong[6] = {0x8A, 0x80, 1, 2, 3, 4};      /* masked, empty PONG */
    int st = kl_internal_ws_server_on_readable_data(&conn, (uint8_t *)pong, sizeof pong);
    (void)kl_internal_ws_server_auto_ping(&conn, 1100, 30000);
    int open_after = !ws->close_sent;
    int behind = ws->ping_behind;

    kl_drain_free(&ws->drain);
    kl_free(&alloc, ws, sizeof(KlWsServerConn));

    ASSERT_EQ(r1, 1);
    ASSERT_EQ(st, KL_HTTP_CONN_WEBSOCKET);
    ASSERT_EQ(open_after, 1);                              /* the PONG answered the PING */
    ASSERT_EQ(behind, 1);                                  /* the next interval began behind */
}

/* No false positives. A slow reader that sends a PING each interval, with output backed up at
 * every check, stays open: the drain moving answers each interval. A peer with nothing waiting for
 * it, sending a frame each interval, answers every PING and stays open. */
UTEST(auto_ping, a_slow_reader_and_a_reading_sender_stay_open) {
    StallOut slow;
    uint64_t slow_at = stall_run(1, 1, 20000, 1000, &slow);
    ASSERT_EQ(slow_at, (uint64_t)0);
    ASSERT_EQ(slow.state_ok, 1);

    KlAllocator alloc = kl_allocator_default();
    KlWsServerConfig cfg;
    kl_ws_server_config_init(&cfg);
    cfg.ping_interval_ms = 100;
    KlWsServerConn *ws = kl_malloc(&alloc, sizeof(KlWsServerConn));
    ASSERT_TRUE(ws != NULL);
    memset(ws, 0, sizeof(*ws));
    ws->config = &cfg;
    ws->alloc = &alloc;
    ws->next_ping_ms = 1000;
    kl_ws_frame_init(&ws->frame);
    KlHttpConn conn;
    memset(&conn, 0, sizeof(conn));
    conn.stream.fd = -1;
    conn.stream.alloc = &alloc;
    conn.ws = ws;
    ws->conn = &conn;
    kl_drain_init(&ws->drain, blockable_writer, NULL, &alloc);
    ws->drain_enabled = 1;
    g_wb_block = 0;                                        /* the peer reads everything */
    g_wb_len = 0;
    static const uint8_t pong[6] = {0x8A, 0x80, 1, 2, 3, 4};      /* masked, empty PONG */
    int pings = 0, open_all = 1, behind = 0;
    for (uint64_t t = 1000; t <= 20000; t += 100) {
        if (t > 1000)
            (void)kl_internal_ws_server_on_readable_data(&conn, (uint8_t *)pong, sizeof pong);
        g_wb_len = 0;
        pings += kl_internal_ws_server_auto_ping(&conn, t, 1000);
        behind |= ws->ping_behind;
        if (ws->close_sent) open_all = 0;
    }
    kl_drain_free(&ws->drain);
    kl_free(&alloc, ws, sizeof(KlWsServerConn));
    ASSERT_EQ(open_all, 1);
    ASSERT_EQ(behind, 0);
    ASSERT_EQ(pings, 191);                                 /* a PING at every check, each answered */
}

UTEST(cleanup, rejects_unmasked_client_frame) {
    /* RFC 6455 §5.1: server MUST close on unmasked client frame */
    KlAllocator alloc = kl_allocator_default();

    KlWsServerConfig cfg;
    kl_ws_server_config_init(&cfg);

    int fds[2];
    ASSERT_EQ(kl_test_socketpair(fds), 0);

    KlHttpConn conn;
    memset(&conn, 0, sizeof(conn));
    conn.stream.fd = fds[0];
    conn.stream.alloc = &alloc;

    KlWsServerConn *ws = kl_malloc(&alloc, sizeof(KlWsServerConn));
    memset(ws, 0, sizeof(*ws));
    ws->config = &cfg;
    ws->alloc = &alloc;
    ws->conn = &conn;
    kl_ws_frame_init(&ws->frame);
    conn.ws = ws;

    /* Build an unmasked text frame (mask bit = 0) */
    uint8_t buf[16];
    size_t flen = build_frame(buf, 1, 0x1, 0, NULL,
                              (const uint8_t *)"hi", 2);

    int rc = kl_internal_ws_server_on_readable_data(&conn, buf, flen);
    ASSERT_EQ(rc, KL_HTTP_CONN_CLOSED);

    kl_test_closesock(fds[0]);
    kl_test_closesock(fds[1]);
    kl_free(&alloc, ws, sizeof(KlWsServerConn));
}

UTEST(cleanup, null_ws_is_noop) {
    KlHttpConn conn;
    memset(&conn, 0, sizeof(conn));
    conn.ws = NULL;

    kl_internal_ws_server_cleanup(&conn);  /* Should not crash */
    ASSERT_TRUE(conn.ws == NULL);
}

/* ═══════════════════════════════════════════════════════════════════
 * Server teardown: on_close runs while the server's loop is alive
 * ═══════════════════════════════════════════════════════════════════ */

/* kl_http_server_free tells every open WebSocket it closed abnormally (1006). It used to do so
 * after it had freed the event context, so an on_close that cancelled its timer found no heap and
 * one that armed a timer allocated a heap nothing freed again. on_close now runs before the
 * context is freed: the timer is there to cancel, a timer or watcher it arms is released by the
 * free without being delivered, every connection is already marked closing (a frame it sends
 * another connection is never posted on a completion loop), and it may stop the server. */
static KlHttpServer td_srv;
static KlHttpConn *td_conn[2];
static KlWsServerConn *td_ws[2];
static int64_t td_timer[2];
static int td_closes, td_codes_ok, td_cancel_rc[2], td_fired, td_add_ok, td_watch_rc;
static int td_other_closing;
static KlSocketHandle td_wfd;
static void td_timer_fn(void *ud) { (void)ud; td_fired++; }
static void td_watch_fn(KlSocketHandle fd, KlEventMask m, void *ud) {
    (void)fd; (void)m; (void)ud; td_fired++;
}
static void td_on_close(KlWsServerConn *ws, uint16_t code, const char *reason, size_t rlen,
                        void *ud) {
    (void)reason; (void)rlen; (void)ud;
    int i = ws == td_ws[0] ? 0 : 1;
    td_codes_ok += code == 1006;
    td_cancel_rc[i] = kl_timer_cancel(&td_srv.ev, td_timer[i]);
    if (td_closes++ > 0) return;
    td_other_closing = td_conn[1 - i]->comp_closing;
    td_add_ok = kl_timer_add(&td_srv.ev, 0, td_timer_fn, NULL) >= 0;
    td_watch_rc = kl_watcher_add(&td_srv.ev, td_wfd, KL_EVENT_READ, td_watch_fn, NULL);
    (void)kl_ws_server_send_text(td_ws[1 - i], "x", 1);   /* the other connection */
    kl_http_server_stop(&td_srv);
}

UTEST(cleanup, server_free_runs_on_close_while_the_loop_is_alive) {
    KlHttpServerConfig scfg;
    memset(&scfg, 0, sizeof scfg);
    scfg.port = 0;
    scfg.bind_addr = "127.0.0.1";
    scfg.max_connections = 2;
    ASSERT_EQ(kl_http_server_init(&td_srv, &scfg), 0);
    KlWsServerConfig cfg;
    kl_ws_server_config_init(&cfg);
    cfg.callbacks.on_close = td_on_close;

    int pfd[2][2], wfd[2];
    td_closes = td_codes_ok = td_fired = td_add_ok = td_other_closing = 0;
    td_cancel_rc[0] = td_cancel_rc[1] = td_watch_rc = 99;
    for (int i = 0; i < 2; i++) {
        ASSERT_EQ(kl_test_socketpair(pfd[i]), 0);
        td_conn[i] = kl_internal_http_conn_acquire(&td_srv.pool, (KlSocketHandle)pfd[i][1]);
        ASSERT_TRUE(td_conn[i] != NULL);
        KlWsServerConn *ws = kl_malloc(td_conn[i]->stream.alloc, sizeof(KlWsServerConn));
        ASSERT_TRUE(ws != NULL);
        memset(ws, 0, sizeof(*ws));
        ws->config = &cfg;
        ws->alloc = td_conn[i]->stream.alloc;
        ws->conn = td_conn[i];
        td_conn[i]->ws = ws;
        td_conn[i]->state = KL_HTTP_CONN_WEBSOCKET;
        td_ws[i] = ws;
        td_timer[i] = kl_timer_add(&td_srv.ev, 60000, td_timer_fn, NULL);
    }
    ASSERT_EQ(kl_test_socketpair(wfd), 0);
    ASSERT_EQ(1L, kl_test_sockwrite((KlSocketHandle)wfd[1], "w", 1));   /* readable */
    td_wfd = (KlSocketHandle)wfd[0];

    kl_http_server_free(&td_srv);
    int heap_left = td_srv.ev.timers != NULL || td_srv.ev.timer_count != 0;
    int watchers_left = td_srv.ev.watchers != NULL;
    kl_test_closesock(pfd[0][0]);
    kl_test_closesock(pfd[1][0]);
    kl_test_closesock(wfd[0]);
    kl_test_closesock(wfd[1]);
    ASSERT_EQ(2, td_closes);
    ASSERT_EQ(2, td_codes_ok);
    ASSERT_EQ(0, td_cancel_rc[0]);                         /* was -1: the heap was already gone */
    ASSERT_EQ(0, td_cancel_rc[1]);
    ASSERT_EQ(1, td_other_closing);                        /* every slot closing before any on_close */
    ASSERT_TRUE(td_add_ok);
    ASSERT_EQ(0, td_watch_rc);
    ASSERT_EQ(0, td_fired);                                /* nothing armed there is delivered */
    ASSERT_FALSE(heap_left);                               /* was 1: a heap nothing freed */
    ASSERT_FALSE(watchers_left);
}

UTEST_MAIN();
