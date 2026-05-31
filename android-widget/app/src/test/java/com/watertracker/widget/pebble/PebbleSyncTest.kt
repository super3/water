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

    private fun todaySumOf(s: DataStore<Preferences>) = runBlocking {
        sumForDay(WaterRepository.snapshot(s).entries, LocalDate.now())
    }

    @Test
    fun log_addsEntryTodayAndReportsChange() = runBlocking {
        val nowSec = System.currentTimeMillis() / 1000
        val changed = applyWatchOp(store, seq = 1L, logOz = 12, logTsSec = nowSec, removeLast = false)
        assertTrue(changed)
        assertEquals(12, todaySumOf(store))
    }

    @Test
    fun log_withoutTimestamp_stillLandsToday() = runBlocking {
        val changed = applyWatchOp(store, seq = null, logOz = 8, logTsSec = null, removeLast = false)
        assertTrue(changed)
        assertEquals(8, todaySumOf(store))
    }

    @Test
    fun resentSeq_isDeduped() = runBlocking {
        assertTrue(applyWatchOp(store, seq = 5L, logOz = 16, logTsSec = null, removeLast = false))
        // Same seq resent (e.g. a lost ACK) must not apply again.
        val again = applyWatchOp(store, seq = 5L, logOz = 16, logTsSec = null, removeLast = false)
        assertFalse(again)
        assertEquals(16, todaySumOf(store))
    }

    @Test
    fun higherSeq_appliesAfterEarlierOne() = runBlocking {
        applyWatchOp(store, seq = 5L, logOz = 10, logTsSec = null, removeLast = false)
        val changed = applyWatchOp(store, seq = 6L, logOz = 10, logTsSec = null, removeLast = false)
        assertTrue(changed)
        assertEquals(20, todaySumOf(store))
    }

    @Test
    fun removeLast_deletesMostRecentTodayEntry() = runBlocking {
        applyWatchOp(store, seq = 1L, logOz = 8, logTsSec = null, removeLast = false)
        applyWatchOp(store, seq = 2L, logOz = 16, logTsSec = null, removeLast = false)
        val changed = applyWatchOp(store, seq = 3L, logOz = null, logTsSec = null, removeLast = true)
        assertTrue(changed)
        // One of the two entries removed; total drops below the 24oz that both summed to.
        assertTrue(todaySumOf(store) < 24)
    }

    @Test
    fun removeLast_withNothingToday_reportsNoChange() = runBlocking {
        val changed = applyWatchOp(store, seq = 1L, logOz = null, logTsSec = null, removeLast = true)
        assertFalse(changed)
        assertEquals(0, todaySumOf(store))
    }

    @Test
    fun nullSeq_appliesAndDoesNotAdvanceHighWaterMark() = runBlocking {
        // A seq-less op applies, and leaves the high-water mark at its default so it never blocks.
        applyWatchOp(store, seq = null, logOz = 8, logTsSec = null, removeLast = false)
        assertEquals(0L, WaterRepository.lastWatchSeq(store))
    }
}
