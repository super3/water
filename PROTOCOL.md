# Watch ↔ Phone Sync Protocol

The Pebble watchapp (`pebble/`) and the Android app (`android-widget/`) exchange
data through the **Core Devices "Pebble" app** using **PebbleKit 2**
(`io.rebble.pebblekit2`). The watch speaks Pebble's **AppMessage** protocol to the
Core app over Bluetooth; the Core app relays those messages to/from our Android app
via a **bound service** (not the old broadcast-based classic PebbleKit — the Core
app does not implement that path).

This file is the single source of truth for the contract — change it here first,
then update both sides.

> **The watch is standalone-first.** It owns its drink size, daily goal, the
> midnight reset, a rolling 30-day history, and the streak entirely on-device,
> and is fully usable with no phone. Everything below is an *optional mirror*:
> when the companion Android app is present these messages keep the two in sync,
> but none of it is required for the watch to work. Daily reset, history, and
> streak are watch-only — they never touch the wire — so the message format is
> unchanged.

## UUID

```
6b329be5-682a-4283-892b-d596790bdfb1
```

- Watch: `pebble/package.json` → `pebble.uuid`
- Android: `PebbleProtocol.APP_UUID` in `PebbleSync.kt`

### Read-only subscriber: the watchface

```
c4b4bf1f-46b1-4bcd-a65d-81e96d4ffcc5
```

A separate Casio-style **watchface** (project `~/Code/watchface`) displays today's
water total. It is a **read-only subscriber**: it declares the same companion
(`com.watertracker.widget`), mirrors the same `messageKeys`, sends `RequestSync`,
and renders `TodayOz` / `GoalOz`. It never logs (`LogOz` / `RemoveLast`), so it
adds nothing to the wire format.

The phone serves it for free: `pushStateToPebble` sends today's snapshot to **every
UUID in `PebbleProtocol.PUSH_UUIDS`** (TapSip + the watchface). PebbleKit 2 only
delivers to the watchapp that is currently open, so whichever is on screen receives
it and the other send is a harmless no-op. To add another reader, append its UUID
to `PUSH_UUIDS`.

## Authorizing the Android app (required)

The Core app only relays messages to an Android package that the watchapp lists as
its companion. `pebble/package.json` must contain:

```json
"companionApp": { "android": { "url": "...", "apps": [ { "package": "com.watertracker.widget" } ] } }
```

This must be present in the **built bundle's** `appinfo.json` — run `pebble clean`
before `pebble build` if you change it, since an incremental build can ship a stale
`appinfo.json` and silently break relaying.

## Units

All water amounts are in **fluid ounces (oz)**, matching the Android data model
(`WaterModel.kt`, `WT_GOAL_DEFAULT = 64`, `WaterRepository.INCREMENT = 8`).

## Message keys

The Pebble SDK assigns each `messageKeys` entry an integer starting at **10000**, in
the order listed in `pebble/package.json` (see `pebble/build/js/message_keys.json`).
Both sides must use these exact numbers — they are NOT 0-based indices.

| Key           | Number | Type   | Direction      | Meaning                                            |
| ------------- | ------ | ------ | -------------- | -------------------------------------------------- |
| `TodayOz`     | 10000  | int32  | phone → watch  | Today's total intake, in oz.                       |
| `GoalOz`      | 10001  | int32  | phone ↔ watch  | Daily goal, in oz. Either side can change it; the other adopts it. |
| `LogOz`       | 10002  | int32  | watch → phone  | Log a glass: add this many oz (UP = +8).           |
| `RequestSync` | 10003  | uint8  | watch → phone  | "Send me the current totals." Value is always `1`. |
| `RemoveLast`  | 10004  | uint8  | watch → phone  | Delete the most recent entry logged today (DOWN).  |
| `WatchSeq`    | 10005  | int32  | watch → phone  | Unique, monotonic op id (de-dup key). Sent with `LogOz`/`RemoveLast`. |
| `LogTs`       | 10006  | int32  | watch → phone  | The watch's clock (unix seconds). Sent with `LogOz` (when the op was logged) and `RemoveLast` (so the phone removes from the day the watch was showing, not whatever "today" is when it processes the message). |
| `History`     | 10007  | bytes  | phone ↔ watch  | Packed per-day totals for backfill (see below). Each record is little-endian `int32 serial-day + uint16 total-oz` (6 bytes); the blob is an array of records. Sent by both sides on sync. |

On the watch these are `MESSAGE_KEY_TodayOz`, etc. On Android they are the `UInt`
constants in `PebbleProtocol` (`KEY_TODAY_OZ = 10000u`, …). Numbers received from the
watch always arrive as `Int32` or `UInt32` regardless of their size on the watch.

## Flows

### Watch opens
- The Core app calls the Android listener's `onAppOpened`, which pushes
  `TodayOz` + `GoalOz`.
- The watch also sends `RequestSync = 1` on launch as a belt-and-suspenders pull.
- The watch caches the last-known values in persistent storage, so the ring is
  correct immediately on launch even before the phone replies.

### Offline-tolerant logging (the watch's sync layer)

The watch keeps a **persistent queue** of pending "add a glass" ops so logs made
while the phone is locked / out of range are never lost and the ring never
reverts. Each op carries a unique monotonic `WatchSeq` and the `LogTs` it was
logged at.

- **UP** appends an op (`+8`), bumps the displayed total immediately, and tries
  to flush.
- **Flush** sends the front op (`LogOz` + `WatchSeq` + `LogTs`), one in flight at
  a time. The op is removed from the queue only when the phone **ACKs** it
  (PebbleKit 2 turns our `ReceiveResult.Ack` into the AppMessage ACK). Flush is
  retried on launch, on a ~10s timer while open, and whenever a message arrives.
- The watch **ignores incoming `TodayOz` while its queue is non-empty / a send is
  in flight** — otherwise the echo would clobber an optimistic log that hasn't
  reached the phone yet (this was the "ring reverts" bug). Once the queue drains,
  the next echo re-bases the total.
- **DOWN** cancels the most recent *unsynced* op locally if one exists; otherwise
  it subtracts one drink from today's total locally (so it works standalone) and,
  when a phone is connected, also sends `RemoveLast` — with the watch's `LogTs` —
  to delete the phone's most recent entry on that day, so the two stay in agreement.

On the phone, `onMessageReceived`:
1. Reads `WatchSeq`. If `seq <= lastWatchSeq` (a resent op after a lost ACK), it
   **skips applying** but still ACKs + echoes, so the watch advances.
2. Otherwise applies the op — `addEntry(amount, LogTs * 1000)` (recorded at the
   watch's timestamp so it lands on the right day) or deletes the latest entry —
   then stores `seq` as the new `lastWatchSeq`.
3. Pushes the authoritative `TodayOz` + `GoalOz` back.

`WatchSeq` is seeded from the watch clock on first run, so it keeps increasing
across reinstalls and the phone's high-water mark stays valid.

### User logs water on the phone (app or home-screen widget)
1. Android writes through `WaterRepository` (existing behavior, unchanged).
2. `pushStateToPebble(...)` sends `TodayOz` + `GoalOz` + `History` to the watch —
   hooked into the widget action and the app's `persist()` chokepoint.

### History backfill (both directions)
The watch keeps a standalone 30-day history; the phone keeps its own from its
entry log. Neither is required for the other to work, but when connected they
fill in each other's gaps — so installing either app *second* recovers the
history the first one already has.

- **Serial day** = days since 1970-01-01 (epoch day). Both sides key days by this
  so they compare without timezone ambiguity. The watch derives it with
  `water_day_serial(y, m, d)` from localtime; Android uses `LocalDate.toEpochDay()`.
- **Merge rule is max per day.** Each side sends its full known history (today
  included); the receiver keeps `max(mine, theirs)` for each day. Max (not sum) is
  idempotent, so repeated syncs never double-count, and a day that only partially
  synced to one device gets topped up.
- **Watch ← phone:** `water_history_merge` upserts each received day into the ring
  (or `local_total` for today), keeping the larger total.
- **Phone ← watch:** for each day the watch logged more than the phone has, the
  phone adds a *single synthetic entry* (the deficit, at noon of that day) via
  `WaterRepository.addEntry`, so its history/streak/charts reflect the watch's
  days. Days the phone already meets or exceeds are left untouched.
- Both `RequestSync` (watch → phone, on launch/menu) and `pushStateToPebble`
  (phone → watch) carry `History`, and the watch replies with its own `History`
  whenever it receives one — so a single exchange reconciles both directions.

### User changes the daily goal on the watch (options menu)
The goal is bidirectional, but the phone re-pushes its own `GoalOz` after every
message, so a watch change needs a guard against the phone's stale echo:
1. The watch cycles `goal_oz`, sets a `goal_dirty` flag (persisted), redraws, and
   sends `GoalOz` to the phone. The dirty flag is re-sent on the ~10s timer until
   confirmed, so an offline change still propagates once the phone is reachable.
2. The phone applies the goal (`WaterRepository.setGoal`) — independent of the
   `WatchSeq` de-dup gate, since the goal carries no seq and is idempotent —
   refreshes the widget, and echoes `TodayOz` + `GoalOz` back.
3. The watch adopts an incoming `GoalOz` **unless `goal_dirty`** is set. While
   dirty, it ignores echoes that don't match its value (stale) and clears the
   flag when the echo matches (the change has round-tripped). This mirrors the
   `TodayOz` "ignore while pending" rule.

## Delivery notes / caveats

- Requires the Core Devices Pebble app installed and the watch paired/connected.
- **Phone → watch push only lands while our watchapp is open** — PebbleKit 2 returns
  `FailedDifferentAppOpen` otherwise. `onAppOpened` + `RequestSync` make "open the
  app and see the right number" reliable.
- Android side: a `BasePebbleListenerService` registered in the manifest with the
  `io.rebble.pebblekit2.RECEIVE_DATA_FROM_WATCH` intent filter; the Core app binds
  it on demand (works even when our app isn't foregrounded).
- Sending uses `DefaultPebbleSender`; the target Core app is auto-selected via
  `DefaultPebbleAndroidAppPicker`.
