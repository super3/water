package com.watertracker.widget.pebble

import android.content.Context
import android.util.Log
import androidx.datastore.core.DataStore
import androidx.datastore.preferences.core.Preferences
import androidx.glance.appwidget.updateAll
import com.watertracker.widget.WaterTrackerWidget
import com.watertracker.widget.app.Entry
import com.watertracker.widget.app.WaterRepository
import com.watertracker.widget.app.dayOf
import com.watertracker.widget.app.entriesForDay
import com.watertracker.widget.app.sumForDay
import io.rebble.pebblekit2.client.BasePebbleListenerService
import io.rebble.pebblekit2.client.DefaultPebbleSender
import io.rebble.pebblekit2.common.model.PebbleDictionary
import io.rebble.pebblekit2.common.model.PebbleDictionaryItem
import io.rebble.pebblekit2.common.model.ReceiveResult
import io.rebble.pebblekit2.common.model.WatchIdentifier
import kotlinx.coroutines.launch
import java.time.LocalDate
import java.util.UUID

/**
 * Watch <-> phone contract. The single source of truth for these values is
 * /PROTOCOL.md; keep this object and pebble/package.json in step with it.
 *
 * Keys are the integers the Pebble SDK assigns to pebble/package.json -> messageKeys
 * (see pebble/build/js/message_keys.json), NOT 0-based indices.
 */
private const val TAG = "PebbleSync"

object PebbleProtocol {
    val APP_UUID: UUID = UUID.fromString("6b329be5-682a-4283-892b-d596790bdfb1")

    /**
     * The Casio-style watchface (a separate watchapp) is a read-only subscriber:
     * it shows TodayOz/GoalOz but never logs. PebbleKit 2 only delivers to the
     * watchapp currently open, so pushing to both UUIDs is safe — whichever is on
     * screen accepts it and the other is a no-op (FailedDifferentAppOpen).
     */
    val WATCHFACE_UUID: UUID = UUID.fromString("c4b4bf1f-46b1-4bcd-a65d-81e96d4ffcc5")

    /** Every watchapp we push today's totals to. */
    val PUSH_UUIDS: List<UUID> = listOf(APP_UUID, WATCHFACE_UUID)

    const val KEY_TODAY_OZ: UInt = 10000u     // phone -> watch
    const val KEY_GOAL_OZ: UInt = 10001u      // phone <-> watch (either side can change the goal)
    const val KEY_LOG_OZ: UInt = 10002u       // watch -> phone
    const val KEY_REQUEST_SYNC: UInt = 10003u // watch -> phone
    const val KEY_REMOVE_LAST: UInt = 10004u  // watch -> phone (delete most recent entry today)
    const val KEY_WATCH_SEQ: UInt = 10005u    // watch -> phone (op id, for de-dup)
    const val KEY_LOG_TS: UInt = 10006u       // watch -> phone (op timestamp, unix seconds)
    const val KEY_HISTORY: UInt = 10007u      // phone <-> watch (per-day totals, for backfill)
}

/** Reads a dictionary number that arrives as either Int32 or UInt32. */
private fun PebbleDictionary.intValue(key: UInt): Long? =
    (this[key] as? PebbleDictionaryItem.Int32)?.value?.toLong()
        ?: (this[key] as? PebbleDictionaryItem.UInt32)?.value?.toLong()

/** Epoch-day serial (days since 1970-01-01) — the same key the watch uses for a day. */
internal fun serialDay(day: LocalDate): Long = day.toEpochDay()

/** One day's total in the history wire format: oz logged on a serial day. */
internal data class HistDay(val serial: Long, val total: Int)

/**
 * History wire format (shared with the watch): a packed little-endian array of
 * records, each `int32 serial-day + uint16 total-oz` = [HIST_REC_LEN] bytes.
 * Both sides send their full known history and merge by max per day, so whichever
 * app is installed second backfills its history from the other.
 */
internal const val HIST_REC_LEN = 6

internal fun encodeHistory(days: List<HistDay>): ByteArray {
    val buf = ByteArray(days.size * HIST_REC_LEN)
    days.forEachIndexed { i, d ->
        val o = i * HIST_REC_LEN
        val s = d.serial.toInt()
        buf[o] = (s and 0xFF).toByte()
        buf[o + 1] = ((s shr 8) and 0xFF).toByte()
        buf[o + 2] = ((s shr 16) and 0xFF).toByte()
        buf[o + 3] = ((s shr 24) and 0xFF).toByte()
        val t = d.total.coerceIn(0, 0xFFFF)
        buf[o + 4] = (t and 0xFF).toByte()
        buf[o + 5] = ((t shr 8) and 0xFF).toByte()
    }
    return buf
}

internal fun decodeHistory(buf: ByteArray): List<HistDay> {
    val out = ArrayList<HistDay>(buf.size / HIST_REC_LEN)
    var o = 0
    while (o + HIST_REC_LEN <= buf.size) {
        val serial = (buf[o].toLong() and 0xFF) or
            ((buf[o + 1].toLong() and 0xFF) shl 8) or
            ((buf[o + 2].toLong() and 0xFF) shl 16) or
            ((buf[o + 3].toLong() and 0xFF) shl 24)
        val total = (buf[o + 4].toInt() and 0xFF) or ((buf[o + 5].toInt() and 0xFF) shl 8)
        out.add(HistDay(serial, total))
        o += HIST_REC_LEN
    }
    return out
}

/**
 * Push today's total + goal to the watch. Only lands while the watchapp is open
 * (PebbleKit 2 returns FailedDifferentAppOpen otherwise); the watch reconciles via
 * its RequestSync handshake / our onAppOpened push on next launch.
 */
/** Per-day totals for the last [days] days (most recent first), skipping empty days. */
internal fun historyFrom(entries: List<Entry>, days: Int = 30, today: LocalDate = LocalDate.now()): List<HistDay> =
    (0 until days).mapNotNull { back ->
        val d = today.minusDays(back.toLong())
        val total = sumForDay(entries, d)
        if (total > 0) HistDay(serialDay(d), total) else null
    }

suspend fun pushStateToPebble(context: Context) {
    val app = context.applicationContext
    val state = WaterRepository.snapshot(app)
    val today = sumForDay(state.entries, LocalDate.now())
    val data: PebbleDictionary = mapOf(
        PebbleProtocol.KEY_TODAY_OZ to PebbleDictionaryItem.Int32(today),
        PebbleProtocol.KEY_GOAL_OZ to PebbleDictionaryItem.Int32(state.goal),
        PebbleProtocol.KEY_HISTORY to PebbleDictionaryItem.Bytes(encodeHistory(historyFrom(state.entries))),
    )
    // Best-effort: if no Pebble app is installed / connected, sending is a no-op and
    // close() can throw "Service not registered" (the bind never happened). Never let
    // a missing watch crash the caller's coroutine.
    // Push to every subscriber (TapSip + the read-only watchface). PebbleKit 2 only
    // delivers to the watchapp that's currently open, so the others are harmless no-ops.
    val sender = DefaultPebbleSender(app)
    try {
        for (uuid in PebbleProtocol.PUSH_UUIDS) {
            try {
                sender.sendDataToPebble(uuid, data)
            } catch (e: Exception) {
                // Watch unreachable / a different watchapp open. Expected and non-fatal —
                // log at debug for diagnostics, but never crash the caller's coroutine.
                Log.d(TAG, "pushStateToPebble: $uuid unreachable ($today/${state.goal} oz)", e)
            }
        }
    } finally {
        runCatching { sender.close() }
    }
}

/**
 * Applies one decoded watch op to [store], returning whether stored state changed (so the
 * caller can decide to refresh the widget). This is the pure persistence logic with no Android
 * side effects, so it runs against a file-backed DataStore in JVM unit tests (no emulator).
 *
 *  - De-dups resent ops by a monotonic high-water mark: a lost ACK makes the watch resend the
 *    same [seq]; we skip applying it (but the caller still ACKs + echoes so the watch advances).
 *  - [logOz] writes an entry at the watch's timestamp ([logTsSec], unix seconds) so offline logs
 *    land on the right day; falling back to now when absent.
 *  - [removeLast] deletes the most recent entry logged on the day [logTsSec] falls on (the day the
 *    watch was showing), falling back to today when absent. Using the watch's clock keeps the
 *    removal on the intended day even if the phone processes it after a midnight rollover.
 *  - [goalOz] adopts a watch-originated daily-goal change. It is NOT seq-gated (the goal carries
 *    no seq and is idempotent — applying the same value twice is harmless), and a redundant set
 *    to the current goal reports no change.
 */
internal suspend fun applyWatchOp(
    store: DataStore<Preferences>,
    seq: Long?,
    logOz: Int?,
    logTsSec: Long?,
    removeLast: Boolean,
    goalOz: Int? = null,
): Boolean {
    var changed = false

    // The goal is not part of the seq-gated op stream — apply it independently of the de-dup
    // check so a goal-only message (no log) is never dropped as a "resent" op.
    if (goalOz != null && goalOz > 0 && goalOz != WaterRepository.snapshot(store).goal) {
        WaterRepository.setGoal(store, goalOz)
        changed = true
    }

    if (seq != null && seq <= WaterRepository.lastWatchSeq(store)) return changed

    if (logOz != null) {
        val ts = logTsSec?.times(1000L) ?: System.currentTimeMillis()
        WaterRepository.addEntry(store, logOz, ts)
        changed = true
    }
    if (removeLast) {
        val day = logTsSec?.let { dayOf(it * 1000L) } ?: LocalDate.now()
        val state = WaterRepository.snapshot(store)
        entriesForDay(state.entries, day).firstOrNull()?.let { last ->
            WaterRepository.deleteEntry(store, last.id)
            changed = true
        }
    }
    if (seq != null) WaterRepository.setLastWatchSeq(store, seq)
    return changed
}

/**
 * Backfill the phone from the watch's history blob. For each day the watch logged more than the
 * phone has, add a single synthetic entry (at noon of that day) so the phone's total for that day
 * becomes max(phone, watch). Merge is by-max, so it never double-counts on repeated syncs, and
 * days the phone already meets/exceeds are left untouched. Returns whether anything was written.
 *
 * Pure persistence logic over [store], so it's unit-testable on the JVM with no emulator.
 */
internal suspend fun applyHistoryBackfill(store: DataStore<Preferences>, incoming: List<HistDay>): Boolean {
    if (incoming.isEmpty()) return false
    var changed = false
    for (d in incoming) {
        if (d.total <= 0) continue
        val day = LocalDate.ofEpochDay(d.serial)
        val have = sumForDay(WaterRepository.snapshot(store).entries, day)
        val deficit = d.total - have
        if (deficit > 0) {
            // Noon of that day, so the entry lands squarely on the right calendar day.
            val ts = day.atTime(12, 0).atZone(java.time.ZoneId.systemDefault()).toInstant().toEpochMilli()
            WaterRepository.addEntry(store, deficit, ts)
            changed = true
        }
    }
    return changed
}

/**
 * Receives AppMessages from the watch. The Core Devices app binds this service when
 * our watchapp is open (we are listed in the watchapp's package.json companionApp):
 *  - LogOz       -> write an entry through WaterRepository (app + widget update via the
 *                   shared DataStore flow), then reply with the authoritative totals.
 *  - RequestSync -> reply with the current totals.
 *  - onAppOpened -> push totals so the ring is right the moment the watchapp launches.
 */
class PebbleListenerService : BasePebbleListenerService() {

    override suspend fun onMessageReceived(
        watchappUUID: UUID,
        data: PebbleDictionary,
        watch: WatchIdentifier,
    ): ReceiveResult {
        val app = applicationContext
        val store = WaterRepository.store(app)
        var changed = applyWatchOp(
            store = store,
            seq = data.intValue(PebbleProtocol.KEY_WATCH_SEQ),
            logOz = data.intValue(PebbleProtocol.KEY_LOG_OZ)?.toInt(),
            logTsSec = data.intValue(PebbleProtocol.KEY_LOG_TS),
            removeLast = data.containsKey(PebbleProtocol.KEY_REMOVE_LAST),
            goalOz = data.intValue(PebbleProtocol.KEY_GOAL_OZ)?.toInt(),
        )
        // Backfill any days the watch has but the phone is missing/short.
        (data[PebbleProtocol.KEY_HISTORY] as? PebbleDictionaryItem.Bytes)?.let { hist ->
            if (applyHistoryBackfill(store, decodeHistory(hist.value))) changed = true
        }
        if (changed) WaterTrackerWidget().updateAll(app)
        // RequestSync, a log, or a removal all get a fresh authoritative snapshot back
        // (pushStateToPebble includes our history, so the watch backfills in return).
        pushStateToPebble(app)
        return ReceiveResult.Ack
    }

    override fun onAppOpened(watchappUUID: UUID, watch: WatchIdentifier) {
        coroutineScope.launch { pushStateToPebble(applicationContext) }
    }
}
