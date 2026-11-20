package com.syameimarukoa.pscam_recorder

import android.Manifest
import android.content.pm.PackageManager
import android.hardware.usb.UsbDevice
import android.hardware.usb.UsbDeviceConnection
import android.os.Build
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.widget.Toast
import androidx.appcompat.app.AppCompatActivity
import androidx.core.app.ActivityCompat
import androidx.core.content.ContextCompat
import com.google.android.material.button.MaterialButtonToggleGroup
import com.syameimarukoa.pscam_recorder.databinding.ActivityMainBinding
import java.io.File
import java.net.HttpURLConnection
import java.net.URL

class MainActivity : AppCompatActivity() {

    private lateinit var binding: ActivityMainBinding
    private lateinit var usbHelper: UsbHelper
    private val handler = Handler(Looper.getMainLooper())
    private var mode = 0
    private var connected = false
    private var usbConnection: UsbDeviceConnection? = null

    private val firmwareUrl =
        "https://raw.githubusercontent.com/psxdev/OrbisEyeCam/master/bin/firmware.bin"

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        binding = ActivityMainBinding.inflate(layoutInflater)
        setContentView(binding.root)
        usbHelper = UsbHelper(this)

        requestCameraPermissionIfNeeded()

        binding.modeGroup.addOnButtonCheckedListener { _: MaterialButtonToggleGroup, _, isChecked ->
            if (!isChecked) return@addOnButtonCheckedListener
            mode = when (binding.modeGroup.checkedButtonId) {
                R.id.mode0 -> 0
                R.id.mode1 -> 1
                R.id.mode2 -> 2
                else -> 0
            }
            updateStatus("Mode selected: $mode")
        }

        binding.connectButton.setOnClickListener { Thread { connect() }.start() }
        binding.dumpButton.setOnClickListener { startDump() }
        binding.stopButton.setOnClickListener { NativeBridge.stopDump() }

        updateStatus("Native ${NativeBridge.nativeVersion()} - ready")
    }

    private fun requestCameraPermissionIfNeeded() {
        if (ContextCompat.checkSelfPermission(this, Manifest.permission.CAMERA) !=
            PackageManager.PERMISSION_GRANTED
        ) {
            ActivityCompat.requestPermissions(this, arrayOf(Manifest.permission.CAMERA), 2001)
        }
    }

    private fun connect() {
        var device = usbHelper.findDevice(0x05A9, intArrayOf(0x0580))
        val isBoot = device != null
        if (device == null) {
            device = usbHelper.findDevice(0x05A9, intArrayOf(0x058B, 0x058A))
            if (device == null) {
                updateStatus("Camera not found")
                return
            }
        }

        updateStatus("Requesting USB permission for ${device.deviceName}")
        val permissionResult = requestPermission(device)
        if (!permissionResult) {
            updateStatus("USB permission denied")
            return
        }

        val connection = usbHelper.openConnection(device)
        if (connection == null) {
            updateStatus("Cannot open USB device")
            return
        }

        if (isBoot) {
            updateStatus("Uploading firmware")
            val firmware = File(filesDir, "firmware.bin")
            if (!ensureFirmware(firmware)) {
                updateStatus("Firmware download failed")
                connection.close()
                return
            }
            if (NativeBridge.verifyFirmware(firmware.absolutePath) != 0) {
                updateStatus("Firmware verification failed")
                connection.close()
                return
            }
            val configResult = connection.controlTransfer(
                0x00, 0x09, 1, 0, byteArrayOf(), 0, 0, 5000
            )
            android.util.Log.i("PSCamRecorder", "setConfiguration=$configResult")

            val bytes = firmware.readBytes()
            var wIndex = 0x14
            var wValue = 0
            var position = 0
            var uploadOk = true
            while (position < bytes.size) {
                val size = minOf(512, bytes.size - position)
                val written = connection.controlTransfer(
                    0x40, 0x00, wValue, wIndex, bytes, position, size, 5000
                )
                if (position == 0) {
                    android.util.Log.i(
                        "PSCamRecorder",
                        "first chunk: wValue=$wValue wIndex=$wIndex len=$size written=$written"
                    )
                }
                if (written != size) {
                    android.util.Log.i(
                        "PSCamRecorder",
                        "chunk failed at $position: rqt=0x40 rq=0 val=$wValue idx=$wIndex len=$size written=$written"
                    )
                    uploadOk = false
                    break
                }
                if (wValue + size > 0xFFFF) {
                    wIndex++
                }
                wValue += size
                position += size
            }
            if (!uploadOk) {
                updateStatus("Firmware upload failed at offset $position")
                connection.close()
                return
            }
            connection.controlTransfer(
                0x40, 0x00, 0x2200, 0x8018, byteArrayOf(0x5B.toByte()), 1, 5000
            )
            connection.close()
            Thread.sleep(8000)

            device = waitForRunningDevice() ?: run {
                updateStatus("Re-enumeration not detected")
                return
            }
            if (!requestPermission(device)) {
                updateStatus("USB permission denied after re-enumeration")
                return
            }
            val runningConnection = usbHelper.openConnection(device) ?: run {
                updateStatus("Cannot reopen running device")
                return
            }
            usbConnection = runningConnection
            connected = NativeBridge.openRunning(runningConnection.fileDescriptor) == 0
        } else {
            usbConnection = connection
            connected = NativeBridge.openRunning(connection.fileDescriptor) == 0
        }

        updateStatus(if (connected) "Camera connected, mode $mode" else "Open running device failed")
    }

    private fun requestPermission(device: UsbDevice): Boolean {
        var granted = false
        val lock = Object()
        usbHelper.requestPermission(device) { result ->
            granted = result
            synchronized(lock) { lock.notifyAll() }
        }
        synchronized(lock) {
            lock.wait(10000)
        }
        return granted
    }

    private fun waitForRunningDevice(): UsbDevice? {
        for (attempt in 0 until 80) {
            val device = usbHelper.findDevice(0x05A9, intArrayOf(0x058B, 0x058A))
            if (device != null && usbHelper.hasPermission(device)) {
                return device
            }
            Thread.sleep(250)
        }
        return usbHelper.findDevice(0x05A9, intArrayOf(0x058B, 0x058A))
    }

    private fun ensureFirmware(target: File): Boolean {
        if (target.exists() && target.length() == 68032L) {
            return true
        }
        return try {
            val connection = URL(firmwareUrl).openConnection() as HttpURLConnection
            connection.connectTimeout = 10000
            connection.readTimeout = 30000
            connection.inputStream.use { input ->
                target.outputStream().use { output -> input.copyTo(output) }
            }
            target.length() == 68032L
        } catch (exception: Exception) {
            false
        }
    }

    private fun startDump() {
        if (!connected) {
            updateStatus("Connect camera first")
            return
        }
        val directory = getExternalFilesDir(null) ?: filesDir
        val output = File(directory, "dump_${mode}.bin")
        val result = NativeBridge.startDump(output.absolutePath, mode, 32L * 1024L * 1024L)
        if (result != 0) {
            updateStatus("startDump failed: $result")
            return
        }
        updateStatus("Dumping to ${output.absolutePath}")
        pollDump()
    }

    private fun pollDump() {
        handler.postDelayed({
            if (NativeBridge.isStreaming()) {
                updateStatus("Dumped ${NativeBridge.dumpedBytes()} bytes")
                pollDump()
            } else {
                updateStatus("Dump finished: ${NativeBridge.dumpedBytes()} bytes")
            }
        }, 250)
    }

    private fun updateStatus(message: String) {
        handler.post { binding.statusText.text = message }
    }
}
