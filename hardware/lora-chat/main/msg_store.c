#include <string.h>
#include "msg_store.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

static chat_msg_t s_msgs[STORE_CAPACITY];
static uint32_t s_next_seq = 1;     /* seq of the next message */
static uint32_t s_rev;
static SemaphoreHandle_t s_lock;

#define LOCK()   xSemaphoreTake(s_lock, portMAX_DELAY)
#define UNLOCK() xSemaphoreGive(s_lock)

/* Slot for seq, or NULL if it was overwritten / never existed. Call locked. */
static chat_msg_t *slot(uint32_t seq)
{
    if (seq == 0 || seq >= s_next_seq || s_next_seq - seq > STORE_CAPACITY) {
        return NULL;
    }
    chat_msg_t *m = &s_msgs[(seq - 1) % STORE_CAPACITY];
    return m->seq == seq ? m : NULL;
}

void store_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    configASSERT(s_lock);
}

uint32_t store_add(const chat_msg_t *in)
{
    LOCK();
    uint32_t seq = s_next_seq++;
    chat_msg_t *m = &s_msgs[(seq - 1) % STORE_CAPACITY];
    *m = *in;
    m->seq = seq;
    m->rev = ++s_rev;
    m->up_ms = (uint32_t)(esp_timer_get_time() / 1000);
    UNLOCK();
    return seq;
}

bool store_set_status(uint32_t seq, msg_status_t st, uint32_t msg_id, int tries)
{
    LOCK();
    chat_msg_t *m = slot(seq);
    if (m) {
        m->status = st;
        if (msg_id) {
            m->msg_id = msg_id;
        }
        if (tries >= 0) {
            m->tries = (uint8_t)tries;
        }
        m->rev = ++s_rev;
    }
    UNLOCK();
    return m != NULL;
}

int store_add_ack(uint32_t msg_id, uint32_t acker)
{
    int result = -1;
    LOCK();
    uint32_t first = s_next_seq > STORE_CAPACITY ? s_next_seq - STORE_CAPACITY : 1;
    for (uint32_t seq = s_next_seq - 1; seq >= first && seq > 0; seq--) {
        chat_msg_t *m = slot(seq);
        if (!m || !m->outgoing || m->msg_id != msg_id) {
            continue;
        }
        bool known = false;
        for (int i = 0; i < m->nackers; i++) {
            if (m->ackers[i] == acker) {
                known = true;
                break;
            }
        }
        if (!known) {
            if (m->nackers < STORE_MAX_ACKERS) {
                m->ackers[m->nackers] = acker;
            }
            if (m->nackers < 255) {
                m->nackers++;
            }
        }
        if (m->status != MSG_ST_DELIVERED || !known) {
            m->status = MSG_ST_DELIVERED;
            m->rev = ++s_rev;
        }
        result = m->nackers;
        break;
    }
    UNLOCK();
    return result;
}

bool store_next(uint32_t since_rev, uint32_t *cursor, chat_msg_t *out)
{
    bool found = false;
    LOCK();
    uint32_t first = s_next_seq > STORE_CAPACITY ? s_next_seq - STORE_CAPACITY : 1;
    uint32_t seq = *cursor + 1 > first ? *cursor + 1 : first;
    for (; seq < s_next_seq; seq++) {
        chat_msg_t *m = slot(seq);
        if (m && m->rev > since_rev) {
            *out = *m;
            *cursor = seq;
            found = true;
            break;
        }
    }
    UNLOCK();
    return found;
}

int store_last_received(chat_msg_t *out, int max)
{
    int n = 0;
    LOCK();
    for (uint32_t seq = s_next_seq - 1; seq > 0 && n < max; seq--) {
        chat_msg_t *m = slot(seq);
        if (!m) {
            break;
        }
        if (!m->outgoing) {
            out[n++] = *m;
        }
    }
    UNLOCK();
    return n;
}

uint32_t store_revision(void)
{
    LOCK();
    uint32_t r = s_rev;
    UNLOCK();
    return r;
}

const char *store_status_str(uint8_t st)
{
    switch (st) {
    case MSG_ST_RECEIVED:  return "received";
    case MSG_ST_QUEUED:    return "queued";
    case MSG_ST_SENDING:   return "sending";
    case MSG_ST_SENT:      return "sent";
    case MSG_ST_DELIVERED: return "delivered";
    case MSG_ST_NOACK:     return "noack";
    case MSG_ST_FAILED:    return "failed";
    case MSG_ST_STOPPED:   return "stopped";
    }
    return "?";
}
