package com.watertracker.widget

import android.content.Context
import androidx.test.core.app.ApplicationProvider
import androidx.test.ext.junit.runners.AndroidJUnit4
import com.watertracker.widget.app.WaterRepository
import com.watertracker.widget.app.sumForDay
import kotlinx.coroutines.runBlocking
import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Test
import org.junit.runner.RunWith
import java.time.LocalDate

/**
 * Instrumented tests for the home-screen widget glue that needs a real Android runtime:
 * the ring [Bitmap] drawing (android.graphics), the receiver wiring, and the "+" action's
 * persistence. The Glance layout itself is verified on a device via the rest of the suite.
 */
@RunWith(AndroidJUnit4::class)
class WaterWidgetTest {

    private val context = ApplicationProvider.getApplicationContext<Context>()

    @Test
    fun ringBitmap_rendersAtFullTileSizeForEmptyAndPartialProgress() {
        val widget = WaterTrackerWidget()
        val empty = widget.createRingBitmap(0f)     // no progress-arc branch
        val partial = widget.createRingBitmap(0.5f) // progress-arc branch (progress > 0)
        assertEquals(192 * 3, empty.width)
        assertEquals(192 * 3, partial.height)
    }

    @Test
    fun receiver_exposesTheWidget() {
        assertTrue(WaterTrackerWidgetReceiver().glanceAppWidget is WaterTrackerWidget)
    }

    @Test
    fun logIncrement_addsTheWidgetIncrementToday() = runBlocking {
        val today = LocalDate.now()
        val before = sumForDay(WaterRepository.snapshot(context).entries, today)
        logIncrement(context)
        val after = sumForDay(WaterRepository.snapshot(context).entries, today)
        assertEquals(before + WaterRepository.INCREMENT, after)
    }
}
