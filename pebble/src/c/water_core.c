#include "water_core.h"
#include <string.h>

const int WATER_DRINK_SIZES[WATER_DRINK_SIZE_COUNT] = { 8, 12, 16, 24 };
const int WATER_GOALS[WATER_GOAL_COUNT] = { 48, 64, 80, 100, 128 };

static int next_in_list(const int *list, int n, int current) {
  for (int i = 0; i < n; i++) {
    if (list[i] == current) return list[(i + 1) % n];
  }
  return list[0];  // unknown value: snap to the first option
}

void water_init(WaterState *s) {
  memset(s, 0, sizeof(*s));
  s->goal_oz = DEFAULT_GOAL_OZ;
  s->drink_oz = GLASS_OZ;
}

bool water_enqueue_add(WaterState *s, uint32_t now) {
  if (s->queue_len >= MAX_PENDING) return false;  // queue full (very unlikely)
  int amount = s->drink_oz > 0 ? s->drink_oz : GLASS_OZ;
  PendingAdd op = { .seq = s->next_seq++, .amount = amount, .ts = now };
  s->queue[s->queue_len++] = op;
  s->local_total += amount;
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
    if (s->goal_dirty) {
      // The watch changed the goal and is waiting for the phone to confirm.
      // If the phone echoes our value, the change has round-tripped — clear the
      // flag. Otherwise this is a stale echo; ignore it so it doesn't revert us.
      if (goal == s->goal_oz) s->goal_dirty = false;
    } else {
      s->goal_oz = goal;
    }
  }
  // Only adopt the phone's total when fully synced; otherwise an echo would
  // clobber optimistic logs that haven't reached the phone yet.
  if (has_today && water_should_adopt_total(s)) {
    s->local_total = today;
  }
}

int water_change_goal(WaterState *s) {
  s->goal_oz = water_next_goal(s->goal_oz);
  s->goal_dirty = true;
  return s->goal_oz;
}

void water_confirm_goal(WaterState *s) {
  s->goal_dirty = false;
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

int water_next_drink_size(int current) {
  return next_in_list(WATER_DRINK_SIZES, WATER_DRINK_SIZE_COUNT, current);
}

int water_next_goal(int current) {
  return next_in_list(WATER_GOALS, WATER_GOAL_COUNT, current);
}
