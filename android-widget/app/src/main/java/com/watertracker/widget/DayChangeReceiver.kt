package com.watertracker.widget

import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import androidx.glance.appwidget.updateAll
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.launch

/**
 * Refreshes the widget when the local day rolls over. The stored water data does not
 * change at midnight, so without this nudge the widget keeps showing yesterday's total
 * until the next interaction. ACTION_DATE_CHANGED fires at local midnight; the time and
 * timezone actions cover manual clock changes and travel across timezones.
 */
class DayChangeReceiver : BroadcastReceiver() {
    override fun onReceive(context: Context, intent: Intent) {
        val pending = goAsync()
        CoroutineScope(Dispatchers.Default).launch {
            try {
                WaterTrackerWidget().updateAll(context)
            } finally {
                pending.finish()
            }
        }
    }
}
