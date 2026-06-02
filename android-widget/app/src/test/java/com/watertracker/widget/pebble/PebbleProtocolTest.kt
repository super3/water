package com.watertracker.widget.pebble

import org.junit.Assert.assertEquals
import org.junit.Test
import java.util.UUID

/**
 * Pins the watch <-> phone wire contract. These numbers and the app UUID are shared with the
 * watchapp (pebble/package.json) and documented in /PROTOCOL.md — a silent change here would
 * desync the two sides, so assert them explicitly. Pure JVM (no Android), so it runs in the
 * fast unit-test job and is counted by coverage.
 */
class PebbleProtocolTest {

    @Test
    fun appUuid_matchesWatchapp() {
        assertEquals(UUID.fromString("6b329be5-682a-4283-892b-d596790bdfb1"), PebbleProtocol.APP_UUID)
    }

    @Test
    fun messageKeys_matchProtocol() {
        // The Pebble SDK numbers messageKeys from 10000 in package.json order; see PROTOCOL.md.
        assertEquals(10000u, PebbleProtocol.KEY_TODAY_OZ)
        assertEquals(10001u, PebbleProtocol.KEY_GOAL_OZ)
        assertEquals(10002u, PebbleProtocol.KEY_LOG_OZ)
        assertEquals(10003u, PebbleProtocol.KEY_REQUEST_SYNC)
        assertEquals(10004u, PebbleProtocol.KEY_REMOVE_LAST)
        assertEquals(10005u, PebbleProtocol.KEY_WATCH_SEQ)
        assertEquals(10006u, PebbleProtocol.KEY_LOG_TS)
        assertEquals(10007u, PebbleProtocol.KEY_HISTORY)
    }

    @Test
    fun messageKeys_areUnique() {
        val keys = listOf(
            PebbleProtocol.KEY_TODAY_OZ,
            PebbleProtocol.KEY_GOAL_OZ,
            PebbleProtocol.KEY_LOG_OZ,
            PebbleProtocol.KEY_REQUEST_SYNC,
            PebbleProtocol.KEY_REMOVE_LAST,
            PebbleProtocol.KEY_WATCH_SEQ,
            PebbleProtocol.KEY_LOG_TS,
            PebbleProtocol.KEY_HISTORY,
        )
        assertEquals(keys.size, keys.toSet().size)
    }
}
