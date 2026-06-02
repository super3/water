package com.watertracker.widget.pebble

import androidx.datastore.core.DataStore
import androidx.datastore.preferences.core.PreferenceDataStoreFactory
import androidx.datastore.preferences.core.Preferences
import com.watertracker.widget.app.WaterRepository
import com.watertracker.widget.app.sumForDay
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.cancel
import kotlinx.coroutines.runBlocking
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import java.io.File
import java.time.LocalDate

/**
 * JVM unit tests for [applyWatchOp] — the watch-sync decision logic (de-dup, log, remove-last,
 * seq high-water mark) extracted from [PebbleListenerService]. Runs against a real file-backed
 * DataStore on a temp file (no emulator, no PebbleKit), so it's counted by the unit-test
 * coverage job. Each test gets its own isolated store.
 */
class PebbleSyncTest {

    @get:Rule val tmp = TemporaryFolder()

    private lateinit var scope: CoroutineScope
    private lateinit var store: DataStore<Preferences>

    @Before
    fun setUp() {
        scope = CoroutineScope(Dispatchers.IO + SupervisorJob())
        val dir = tmp.newFolder()
        store = PreferenceDataStoreFactory.create(scope = scope) { File(dir, "water.preferences_pb") }
    }

    @After
    fun tearDown() {
        scope.cancel()
    }

    /** Today's logged total in [store]. Suspends (no nested runBlocking) — call inside a test's runBlocking. */
    private suspend fun todaySum(): Int =
        sumForDay(WaterRepository.snapshot(store).entries, LocalDate.now())

    @Test
    fun log_addsEntryTodayAndReportsChange() = runBlocking {
        val nowSec = System.currentTimeMillis() / 1000
        val changed = applyWatchOp(store, seq = 1L, logOz = 12, logTsSec = nowSec, removeLast = false)
        assertTrue(changed)
        assertEquals(12, todaySum())
    }

    @Test
    fun log_withoutTimestamp_stillLandsToday() = runBlocking {
        val changed = applyWatchOp(store, seq = null, logOz = 8, logTsSec = null, removeLast = false)
        assertTrue(changed)
        assertEquals(8, todaySum())
    }

    @Test
    fun resentSeq_isDeduped() = runBlocking {
        assertTrue(applyWatchOp(store, seq = 5L, logOz = 16, logTsSec = null, removeLast = false))
        // Same seq resent (e.g. a lost ACK) must not apply again.
        val again = applyWatchOp(store, seq = 5L, logOz = 16, logTsSec = null, removeLast = false)
        assertFalse(again)
        assertEquals(16, todaySum())
    }

    @Test
    fun higherSeq_appliesAfterEarlierOne() = runBlocking {
        applyWatchOp(store, seq = 5L, logOz = 10, logTsSec = null, removeLast = false)
        val changed = applyWatchOp(store, seq = 6L, logOz = 10, logTsSec = null, removeLast = false)
        assertTrue(changed)
        assertEquals(20, todaySum())
    }

    @Test
    fun removeLast_deletesMostRecentTodayEntry() = runBlocking {
        applyWatchOp(store, seq = 1L, logOz = 8, logTsSec = null, removeLast = false)
        applyWatchOp(store, seq = 2L, logOz = 16, logTsSec = null, removeLast = false)
        val changed = applyWatchOp(store, seq = 3L, logOz = null, logTsSec = null, removeLast = true)
        assertTrue(changed)
        // One of the two entries was removed, so the 24oz total drops.
        assertTrue(todaySum() < 24)
    }

    @Test
    fun removeLast_withNothingToday_reportsNoChange() = runBlocking {
        val changed = applyWatchOp(store, seq = 1L, logOz = null, logTsSec = null, removeLast = true)
        assertFalse(changed)
        assertEquals(0, todaySum())
    }

    @Test
    fun removeLast_targetsTheDayOfItsTimestampNotToday() = runBlocking {
        // An entry logged yesterday (e.g. the watch logged just before midnight; the phone
        // processes the removal after midnight). A RemoveLast carrying yesterday's timestamp
        // must remove from yesterday, leaving today untouched.
        val yesterdaySec = (System.currentTimeMillis() - 24L * 60 * 60 * 1000) / 1000
        applyWatchOp(store, seq = 1L, logOz = 8, logTsSec = yesterdaySec, removeLast = false)
        applyWatchOp(store, seq = 2L, logOz = 16, logTsSec = System.currentTimeMillis() / 1000, removeLast = false)
        assertEquals(16, todaySum())

        val changed = applyWatchOp(store, seq = 3L, logOz = null, logTsSec = yesterdaySec, removeLast = true)
        assertTrue(changed)
        // Today's entry survives; the yesterday entry was the one removed.
        assertEquals(16, todaySum())
    }

    @Test
    fun nullSeq_appliesAndDoesNotAdvanceHighWaterMark() = runBlocking {
        // A seq-less op applies, and leaves the high-water mark at its default so it never blocks.
        applyWatchOp(store, seq = null, logOz = 8, logTsSec = null, removeLast = false)
        assertEquals(0L, WaterRepository.lastWatchSeq(store))
    }

    @Test
    fun goalChange_isApplied() = runBlocking {
        val changed = applyWatchOp(store, seq = null, logOz = null, logTsSec = null, removeLast = false, goalOz = 80)
        assertTrue(changed)
        assertEquals(80, WaterRepository.snapshot(store).goal)
    }

    @Test
    fun goalChange_sameValue_reportsNoChange() = runBlocking {
        WaterRepository.setGoal(store, 80)
        val changed = applyWatchOp(store, seq = null, logOz = null, logTsSec = null, removeLast = false, goalOz = 80)
        assertFalse(changed)
        assertEquals(80, WaterRepository.snapshot(store).goal)
    }

    @Test
    fun goalChange_isNotSeqGated() = runBlocking {
        // Advance the high-water mark, then send a goal carrying an already-seen seq (as it would
        // ride along with a resent log). The goal must still apply — it's idempotent, not seq-gated.
        applyWatchOp(store, seq = 5L, logOz = 8, logTsSec = null, removeLast = false)
        val changed = applyWatchOp(store, seq = 5L, logOz = null, logTsSec = null, removeLast = false, goalOz = 100)
        assertTrue(changed)
        assertEquals(100, WaterRepository.snapshot(store).goal)
    }

    @Test
    fun goalChange_ignoresNonPositive() = runBlocking {
        val before = WaterRepository.snapshot(store).goal
        val changed = applyWatchOp(store, seq = null, logOz = null, logTsSec = null, removeLast = false, goalOz = 0)
        assertFalse(changed)
        assertEquals(before, WaterRepository.snapshot(store).goal)
    }

    @Test
    fun goalAndLog_inOneMessage_bothApply() = runBlocking {
        val changed = applyWatchOp(store, seq = 1L, logOz = 16, logTsSec = null, removeLast = false, goalOz = 96)
        assertTrue(changed)
        assertEquals(16, todaySum())
        assertEquals(96, WaterRepository.snapshot(store).goal)
    }
}
