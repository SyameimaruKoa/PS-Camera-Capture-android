package com.syameimarukoa.pscam_recorder

import android.app.PendingIntent
import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.hardware.usb.UsbDevice
import android.hardware.usb.UsbDeviceConnection
import android.hardware.usb.UsbManager
import android.os.Build

class UsbHelper(private val context: Context) {

    private val manager = context.getSystemService(Context.USB_SERVICE) as UsbManager
    private var pendingCallback: ((Boolean) -> Unit)? = null
    private var registeredReceiver: BroadcastReceiver? = null

    fun findDevice(vendorId: Int, productIds: IntArray): UsbDevice? {
        return manager.deviceList.values.firstOrNull { device ->
            device.vendorId == vendorId && device.productId in productIds
        }
    }

    fun requestPermission(device: UsbDevice, callback: (Boolean) -> Unit) {
        pendingCallback = callback
        val action = "${context.packageName}.USB_PERMISSION"
        val receiver = object : BroadcastReceiver() {
            override fun onReceive(context: Context, intent: Intent) {
                if (intent.action != action) {
                    return
                }
                val granted = intent.getBooleanExtra(UsbManager.EXTRA_PERMISSION_GRANTED, false)
                unregister()
                pendingCallback?.invoke(granted)
                pendingCallback = null
            }
        }
        registeredReceiver = receiver
        val filter = IntentFilter(action)
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
            context.registerReceiver(receiver, filter, Context.RECEIVER_EXPORTED)
        } else {
            context.registerReceiver(receiver, filter)
        }

        val intent = Intent(action).setPackage(context.packageName)
        val flags = PendingIntent.FLAG_UPDATE_CURRENT or PendingIntent.FLAG_MUTABLE
        val pendingIntent = PendingIntent.getBroadcast(context, 1001, intent, flags)
        manager.requestPermission(device, pendingIntent)
    }

    fun openConnection(device: UsbDevice): UsbDeviceConnection? = manager.openDevice(device)

    fun openFd(device: UsbDevice): Int? = openConnection(device)?.fileDescriptor

    fun hasPermission(device: UsbDevice): Boolean = manager.hasPermission(device)

    private fun unregister() {
        registeredReceiver?.let {
            runCatching { context.unregisterReceiver(it) }
            registeredReceiver = null
        }
    }
}
