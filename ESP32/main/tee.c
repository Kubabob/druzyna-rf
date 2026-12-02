#include "tee.h"

#include "sdkconfig.h"

#if CONFIG_UPLINK_ENABLE

#include <stdio.h>
#include <string.h>
#include <sys/reent.h>

#include "freertos/FreeRTOS.h"
#include "freertos/ringbuf.h"

#define TEE_LINE_MAX   1600
#define QUEUE_SIZE 8192

static FILE *s_uart;
static RingbufHandle_t s_ring;
static volatile bool s_enabled;

/* Line assembly state. Only touched from tee_write(), which newlib calls with
 * the stdout lock held, so it needs no lock of its own. */
static char s_line[TEE_LINE_MAX];
static size_t s_len;
static bool s_skip;

#if CONFIG_UPLINK_MIRROR_CONSOLE
static bool is_log_line(const char *l, size_t n)
{
    if (n >= 1 && l[0] == '\033') {
        return true;
    }
    return n >= 3 && strchr("EWIDV", l[0]) != NULL && l[1] == ' ' && l[2] == '(';
}
#endif

static bool wanted(const char *l, size_t n)
{
    if (n >= 3 && memcmp(l, "#J:", 3) == 0) {
        return true;
    }
#if CONFIG_UPLINK_MIRROR_JSON
    return false;
#elif CONFIG_UPLINK_MIRROR_CONSOLE
    return !is_log_line(l, n);
#else
    return true;
#endif
}

static void line_done(void)
{
    if (!s_skip && s_len > 0 && s_enabled && wanted(s_line, s_len)) {
        s_line[s_len] = '\n';
        /* Never block: a full queue drops the line instead of stalling the printer. */
        xRingbufferSend(s_ring, s_line, s_len + 1, 0);
    }
    s_len = 0;
    s_skip = false;
}

static int tee_write(void *cookie, const char *buf, int n)
{
    (void)cookie;
    fwrite(buf, 1, n, s_uart);
    fflush(s_uart);

    for (int i = 0; i < n; i++) {
        char c = buf[i];
        if (c == '\n') {
            line_done();
            continue;
        }
        if (s_skip || c == '\r') {
            continue;
        }
        if (s_len == 0 && c == '#' && i + 2 < n && buf[i + 1] == 'C' && buf[i + 2] == ':') {
            s_skip = true;
            continue;
        }
        if (s_len < TEE_LINE_MAX - 1) {
            s_line[s_len++] = c;
        } else {
            s_skip = true;  /* longer than any datagram we would send */
        }
    }
    /* Always report the whole chunk as written: a short count makes newlib
     * write it again, which would repeat the line on the UART and the queue. */
    return n;
}

esp_err_t tee_init(void)
{
    s_ring = xRingbufferCreate(QUEUE_SIZE, RINGBUF_TYPE_NOSPLIT);
    if (s_ring == NULL) {
        return ESP_ERR_NO_MEM;
    }
    s_uart = stdout;
    FILE *f = funopen(NULL, NULL, tee_write, NULL, NULL);
    if (f == NULL) {
        return ESP_FAIL;
    }
    setvbuf(f, NULL, _IOLBF, 256);
    /* New tasks copy their stdout from the global reent; this task needs its own. */
    _REENT_STDOUT(_GLOBAL_REENT) = f;
    stdout = f;
    return ESP_OK;
}

void tee_set_enabled(bool on)
{
    s_enabled = on;
}

size_t tee_take(char *buf, size_t len)
{
    /* A line that did not fit the previous datagram goes first in the next one. */
    static char carry[TEE_LINE_MAX + 1];
    static size_t carry_len;

    size_t used = 0;
    if (carry_len > 0) {
        if (carry_len > len) {
            carry_len = 0;
            return 0;
        }
        memcpy(buf, carry, carry_len);
        used = carry_len;
        carry_len = 0;
    }
    for (;;) {
        size_t n;
        char *item = xRingbufferReceive(s_ring, &n, 0);
        if (item == NULL) {
            return used;
        }
        if (used + n > len) {
            memcpy(carry, item, n);
            carry_len = n;
            vRingbufferReturnItem(s_ring, item);
            return used;
        }
        memcpy(buf + used, item, n);
        used += n;
        vRingbufferReturnItem(s_ring, item);
    }
}

#else /* !CONFIG_UPLINK_ENABLE */

esp_err_t tee_init(void)
{
    return ESP_OK;
}

void tee_set_enabled(bool on)
{
    (void)on;
}

size_t tee_take(char *buf, size_t len)
{
    (void)buf;
    (void)len;
    return 0;
}

#endif
