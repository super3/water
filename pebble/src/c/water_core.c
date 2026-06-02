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
  if (s->local_total < 0) s->local_total = 0;
  s->queue_len--;
  return true;
}

int water_subtract(WaterState *s) {
  if (s->local_total <= 0) return 0;
  int amount = s->drink_oz > 0 ? s->drink_oz : GLASS_OZ;
  if (amount > s->local_total) amount = s->local_total;
  s->local_total -= amount;
  return amount;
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

// ---- Calendar / history / streak ------------------------------------------

// Days from civil date, after Howard Hinnant's public-domain algorithm. Returns
// days since 1970-01-01 for a proleptic Gregorian date; March-based internally
// so the leap day lands at the end of the cycle.
int32_t water_day_serial(int year, int month, int day) {
  int y = year - (month <= 2);
  int32_t era = (y >= 0 ? y : y - 399) / 400;
  int yoe = y - (int)era * 400;                             // [0, 399]
  int mp = month + (month > 2 ? -3 : 9);                    // [0, 11]
  int doy = (153 * mp + 2) / 5 + day - 1;                   // [0, 365]
  int doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;          // [0, 146096]
  return era * 146097 + doe - 719468;
}

int water_day_of_week(int32_t day) {
  // 1970-01-01 (serial 0) was a Thursday (4). Normalise into [0, 6] = Sun..Sat.
  int dow = (int)((day % 7 + 4) % 7);
  return dow < 0 ? dow + 7 : dow;
}

void water_history_push(WaterState *s, int32_t day, int total) {
  int n = s->history_len < HISTORY_DAYS ? s->history_len + 1 : HISTORY_DAYS;
  for (int i = n - 1; i > 0; i--) s->history[i] = s->history[i - 1];
  s->history[0].day = day;
  s->history[0].total = total;
  s->history_len = n;
}

bool water_rollover(WaterState *s, int32_t today) {
  if (s->today_day == 0) {        // first run: adopt today, nothing to archive
    s->today_day = today;
    return false;
  }
  if (today == s->today_day) return false;
  if (today > s->today_day) {     // a new day began: archive and reset
    water_history_push(s, s->today_day, s->local_total);
    s->today_day = today;
    s->local_total = 0;
    return true;
  }
  s->today_day = today;           // clock moved backwards: re-base, don't archive
  return false;
}

int water_total_for_day(const WaterState *s, int32_t day) {
  if (day == s->today_day) return s->local_total;
  for (int i = 0; i < s->history_len; i++) {
    if (s->history[i].day == day) return s->history[i].total;
  }
  return 0;
}

void water_history_merge(WaterState *s, int32_t day, int total) {
  if (day <= 0 || total <= 0) return;  // nothing useful to merge

  // Today lives in local_total, not the history ring.
  if (s->today_day != 0 && day == s->today_day) {
    if (total > s->local_total) s->local_total = total;
    return;
  }

  // Existing archived day: keep the larger of the two totals.
  for (int i = 0; i < s->history_len; i++) {
    if (s->history[i].day == day) {
      if (total > s->history[i].total) s->history[i].total = total;
      return;
    }
  }

  // A day we don't have yet. Insert it keeping history sorted newest-first, so
  // the chart and streak walk read correctly. Drop the oldest if full.
  int n = s->history_len;
  int pos = n;                                   // default: append at the end
  for (int i = 0; i < n; i++) {
    if (day > s->history[i].day) { pos = i; break; }
  }
  if (n >= HISTORY_DAYS) {
    if (pos >= HISTORY_DAYS) return;             // older than everything kept
    n = HISTORY_DAYS - 1;                        // drop the oldest to make room
  }
  for (int i = n; i > pos; i--) s->history[i] = s->history[i - 1];
  s->history[pos].day = day;
  s->history[pos].total = total;
  s->history_len = n + 1;
}

int water_streak(const WaterState *s) {
  if (s->today_day == 0) return 0;
  int goal = s->goal_oz > 0 ? s->goal_oz : DEFAULT_GOAL_OZ;
  int streak = 0;
  // Today counts only once it has met the goal; until then it's still in
  // progress and must not break a run, so we resume from yesterday.
  if (water_total_for_day(s, s->today_day) >= goal) streak = 1;
  for (int32_t day = s->today_day - 1; water_total_for_day(s, day) >= goal; day--) {
    streak++;
  }
  return streak;
}

void water_clamp_history(WaterState *s) {
  if (s->history_len > HISTORY_DAYS) s->history_len = HISTORY_DAYS;
  if (s->history_len < 0) s->history_len = 0;
}
