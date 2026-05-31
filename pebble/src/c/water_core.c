#include "water_core.h"
#include <string.h>

void water_init(WaterState *s) {
  memset(s, 0, sizeof(*s));
  s->goal_oz = DEFAULT_GOAL_OZ;
}

bool water_enqueue_add(WaterState *s, uint32_t now) {
  if (s->queue_len >= MAX_PENDING) return false;  // queue full (very unlikely)
  PendingAdd op = { .seq = s->next_seq++, .amount = GLASS_OZ, .ts = now };
  s->queue[s->queue_len++] = op;
  s->local_total += GLASS_OZ;
  return true;
}

bool water_undo_pending(WaterState *s) {
  if (s->queue_len == 0) return false;
  s->local_total -= s->queue[s->queue_len - 1].amount;
  s->queue_len--;
  return true;
}

bool water_peek_flush(const WaterState *s, PendingAdd *out) {
  if (s->inflight || s->queue_len == 0) return false;
  *out = s->queue[0];
  return true;
}

void water_mark_inflight(WaterState *s, uint32_t seq) {
  s->inflight = true;
  s->inflight_seq = seq;
}

void water_ack_inflight(WaterState *s) {
  if (!s->inflight) return;
  for (int i = 0; i < s->queue_len; i++) {
    if (s->queue[i].seq == s->inflight_seq) {
      for (int j = i + 1; j < s->queue_len; j++) s->queue[j - 1] = s->queue[j];
      s->queue_len--;
      break;
    }
  }
  s->inflight = false;
}

void water_clear_inflight(WaterState *s) {
  s->inflight = false;  // retried on the next timer / message
}

bool water_should_adopt_total(const WaterState *s) {
  return s->queue_len == 0 && !s->inflight;
}

void water_apply_remote(WaterState *s, bool has_goal, int goal,
                        bool has_today, int today) {
  if (has_goal) {
    s->goal_oz = goal;
  }
  // Only adopt the phone's total when fully synced; otherwise an echo would
  // clobber optimistic logs that haven't reached the phone yet.
  if (has_today && water_should_adopt_total(s)) {
    s->local_total = today;
  }
}

int32_t water_ring_end_angle(const WaterState *s, int32_t trig_max_angle) {
  int goal = s->goal_oz > 0 ? s->goal_oz : DEFAULT_GOAL_OZ;
  int filled = s->local_total > goal ? goal
             : (s->local_total < 0 ? 0 : s->local_total);
  return trig_max_angle * filled / goal;
}

void water_clamp_queue(WaterState *s) {
  if (s->queue_len > MAX_PENDING) s->queue_len = MAX_PENDING;
  if (s->queue_len < 0) s->queue_len = 0;
}

uint32_t water_take_seq(WaterState *s) {
  return s->next_seq++;
}
