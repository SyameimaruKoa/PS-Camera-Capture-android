package com.syameimarukoa.pscam_recorder

import android.Manifest
import android.content.BroadcastReceiver
import android.content.ComponentName
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.content.ServiceConnection
import android.content.pm.PackageManager
import android.media.MediaCodec
import android.media.MediaCodecList
import android.media.MediaFormat
import android.os.Bundle
import android.os.Handler
import android.os.IBinder
import android.os.Looper
import android.view.Surface
import android.view.SurfaceHolder
import android.widget.LinearLayout
import android.widget.SeekBar
import android.widget.ScrollView
import android.widget.TextView
import androidx.appcompat.app.AlertDialog
import androidx.appcompat.app.AppCompatActivity
import androidx.constraintlayout.widget.ConstraintLayout
import androidx.core.app.ActivityCompat
import androidx.core.content.ContextCompat
import com.google.android.material.button.MaterialButtonToggleGroup
import com.syameimarukoa.pscam_recorder.databinding.ActivityMainBinding
import com.topjohnwu.superuser.ipc.RootService
import java.io.File
import java.net.HttpURLConnection
import java.net.URL

class MainActivity : AppCompatActivity() {

    private lateinit var binding: ActivityMainBinding
    private val handler = Handler(Looper.getMainLooper())
    private var mode = 0
    private var connected = false
    private var connecting = false
    private var lastRecording = ""
    private var lastLoad = ""
    private var captureService: ICaptureService? = null
    private var pendingSurface: Surface? = null

    private val statusRunnable = object : Runnable {
        override fun run() {
            refreshStatus()
            handler.postDelayed(this, 200)
        }
    }

    private val commandReceiver = object : BroadcastReceiver() {
        override fun onReceive(context: Context, intent: Intent) {
            when (intent.action) {
                ACTION_CONNECT -> Thread { connectCamera() }.start()
                ACTION_STOP -> Thread { stopRecording() }.start()
                ACTION_GET_STATUS -> Thread {
                    android.util.Log.i("PSCamRecorder", "status=${captureService?.getStatus()}")
                }.start()
                ACTION_GET_CONTROLS -> Thread { logControls() }.start()
                ACTION_SET_CONTROL -> Thread {
                    setControl(
                        intent.getIntExtra("id", 0),
                        intent.getIntExtra("value", 0)
                    )
                }.start()
            }
        }
    }

    private val firmwareUrl =
        "https://raw.githubusercontent.com/psxdev/OrbisEyeCam/master/bin/firmware.bin"

    private val connection: ServiceConnection = object : ServiceConnection {
        override fun onServiceConnected(name: ComponentName?, service: IBinder?) {
            captureService = ICaptureService.Stub.asInterface(service)
            pendingSurface?.let { surface ->
                Thread { captureService?.setPreviewSurface(surface) }.start()
            }
            updateStatus("Root service connected")
        }

        override fun onServiceDisconnected(name: ComponentName?) {
            captureService = null
            connected = false
            updateStatus("Root service disconnected, reconnecting...")
            handler.postDelayed({
                RootService.bind(Intent(this@MainActivity, RootCaptureService::class.java), connection)
            }, 1000)
        }
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        binding = ActivityMainBinding.inflate(layoutInflater)
        setContentView(binding.root)

        requestCameraPermissionIfNeeded()
        RootService.bind(Intent(this, RootCaptureService::class.java), connection)
        ContextCompat.registerReceiver(
            this,
            commandReceiver,
            IntentFilter().apply {
                addAction(ACTION_CONNECT)
                addAction(ACTION_STOP)
                addAction(ACTION_GET_STATUS)
                addAction(ACTION_GET_CONTROLS)
                addAction(ACTION_SET_CONTROL)
            },
            ContextCompat.RECEIVER_EXPORTED
        )

        binding.previewView.holder.addCallback(object : SurfaceHolder.Callback {
            override fun surfaceCreated(holder: SurfaceHolder) {
                pendingSurface = holder.surface
                Thread { captureService?.setPreviewSurface(pendingSurface) }.start()
            }

            override fun surfaceChanged(holder: SurfaceHolder, format: Int, width: Int, height: Int) =
                Unit

            override fun surfaceDestroyed(holder: SurfaceHolder) {
                pendingSurface = null
                Thread { captureService?.setPreviewSurface(null) }.start()
            }
        })

        binding.modeGroup.addOnButtonCheckedListener { _: MaterialButtonToggleGroup, _, isChecked ->
            if (!isChecked) return@addOnButtonCheckedListener
            mode = when (binding.modeGroup.checkedButtonId) {
                R.id.mode0 -> 0
                R.id.mode1 -> 1
                R.id.mode2 -> 2
                else -> 0
            }
            updateStatus("Mode selected: $mode")
            val params = binding.previewView.layoutParams as ConstraintLayout.LayoutParams
            params.dimensionRatio = when (mode) {
                2 -> "H,3.3333:1"
                else -> "H,3.2:1"
            }
            binding.previewView.layoutParams = params
            if (connected) {
                Thread {
                    captureService?.disconnectCamera()
                    connectCamera()
                }.start()
            }
        }

        binding.settingsButton.setOnClickListener { showCameraSettings() }
        binding.connectButton.setOnClickListener { Thread { connectCamera() }.start() }
        binding.dumpButton.setOnClickListener { startRecording() }
        binding.stopButton.setOnClickListener { stopRecording() }

        updateStatus("Binding root service...")
        handler.post(statusRunnable)
        logVideoEncoders()
        probeVideoEncoder()
    }

    private fun probeVideoEncoder() {
        for (mime in listOf("video/hevc", "video/avc")) {
            for (variant in listOf("minimal", "no-color", "720p")) {
                try {
                    val size = if (variant == "720p") Pair(1280, 720) else Pair(2560, 800)
                    val format = MediaFormat.createVideoFormat(mime, size.first, size.second)
                    format.setInteger(MediaFormat.KEY_BIT_RATE, 8000000)
                    if (variant != "minimal") {
                        format.setInteger(MediaFormat.KEY_FRAME_RATE, 60)
                    }
                    if (variant == "no-color") {
                        format.setInteger(MediaFormat.KEY_COLOR_FORMAT, 2130708361)
                    }
                    val codec = MediaCodec.createEncoderByType(mime)
                    codec.configure(format, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE)
                    android.util.Log.i("PSCamRecorder", "java configure OK $mime $variant")
                    codec.release()
                } catch (exception: Exception) {
                    android.util.Log.i(
                        "PSCamRecorder",
                        "java configure FAIL $mime $variant ${exception.message}"
                    )
                }
            }
        }
    }

    private fun logVideoEncoders() {
        val list = MediaCodecList(MediaCodecList.ALL_CODECS)
        for (info in list.codecInfos) {
            if (!info.isEncoder) continue
            for (type in info.supportedTypes) {
                if (!type.startsWith("video/")) continue
                val capabilities = info.getCapabilitiesForType(type)
                val formats = capabilities.colorFormats.joinToString(",")
                val videoCaps = capabilities.videoCapabilities
                val rates = try {
                    videoCaps?.getSupportedFrameRatesFor(2560, 800)?.toString() ?: "none"
                } catch (exception: Exception) {
                    "unsupported"
                }
                val bitrate = videoCaps?.bitrateRange?.toString() ?: "none"
                android.util.Log.i(
                    "PSCamRecorder",
                    "encoder ${info.name} $type formats=$formats rates2560x800=$rates bitrate=$bitrate"
                )
            }
        }
    }

    override fun onDestroy() {
        handler.removeCallbacks(statusRunnable)
        unregisterReceiver(commandReceiver)
        RootService.unbind(connection)
        super.onDestroy()
    }

    private fun requestCameraPermissionIfNeeded() {
        if (ContextCompat.checkSelfPermission(this, Manifest.permission.CAMERA) !=
            PackageManager.PERMISSION_GRANTED
        ) {
            ActivityCompat.requestPermissions(this, arrayOf(Manifest.permission.CAMERA), 2001)
        }
    }

    private fun connectCamera() {
        val service = captureService ?: run {
            updateStatus("Root service not connected")
            return
        }
        connecting = true
        updateStatus("Checking firmware...")
        val firmware = File(filesDir, "firmware.bin")
        if (!ensureFirmware(firmware)) {
            connecting = false
            updateStatus("Firmware download failed")
            return
        }
        val upload = try {
            service.uploadFirmware(firmware.absolutePath)
        } catch (exception: Exception) {
            connecting = false
            updateStatus("Firmware IPC failed: ${exception.message}")
            return
        }
        if (upload != 0 && upload != -4) {
            connecting = false
            updateStatus("Firmware upload failed: $upload")
            return
        }
        updateStatus("Opening camera...")
        val result = try {
            service.connectCamera(mode)
        } catch (exception: Exception) {
            connecting = false
            updateStatus("Camera IPC failed: ${exception.message}")
            return
        }
        connecting = false
        connected = result == 0
        if (!connected) {
            updateStatus("Camera connect failed: $result")
        }
    }

    private fun startRecording() {
        val service = captureService ?: run {
            updateStatus("Root service not connected")
            return
        }
        if (!connected) {
            updateStatus("Connect camera first")
            return
        }
        val directory = getExternalFilesDir(null) ?: filesDir
        val output = File(directory, "capture_${mode}_${System.currentTimeMillis()}.mp4")
        val result = try {
            service.startRecording(output.absolutePath)
        } catch (exception: Exception) {
            updateStatus("Record IPC failed: ${exception.message}")
            return
        }
        if (result != 0) {
            updateStatus("Record failed: $result")
        } else {
            updateStatus("Recording to ${output.name}")
        }
    }

    private fun stopRecording() {
        val service = captureService ?: run {
            updateStatus("Root service not connected")
            return
        }
        try {
            service.stopRecording()
        } catch (exception: Exception) {
            updateStatus("Stop IPC failed: ${exception.message}")
            return
        }
        updateStatus("Finalizing MP4...")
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

    private fun logControls() {
        val service = captureService ?: run {
            updateStatus("Root service not connected")
            return
        }
        val raw = try {
            service.getControls()
        } catch (exception: Exception) {
            updateStatus("Get controls failed: ${exception.message}")
            return
        }
        android.util.Log.i("PSCamRecorder", "controls=$raw")
        updateStatus("Controls: ${raw.length} chars")
    }

    private fun setControl(id: Int, value: Int) {
        val service = captureService ?: run {
            updateStatus("Root service not connected")
            return
        }
        val result = try {
            service.setControl(id, value)
        } catch (exception: Exception) {
            updateStatus("Set control failed: ${exception.message}")
            return
        }
        updateStatus("setControl $id=$value result=$result")
    }

    private data class CameraControl(
        val id: Int,
        val name: String,
        val min: Int,
        val max: Int,
        val step: Int,
        val default: Int,
        val value: Int
    )

    private fun showCameraSettings() {
        val service = captureService ?: run {
            updateStatus("Root service not connected")
            return
        }
        val raw = try {
            service.getControls()
        } catch (exception: Exception) {
            updateStatus("Get controls failed: ${exception.message}")
            return
        }
        val controls = raw.split(";").mapNotNull { entry ->
            val parts = entry.split("|")
            if (parts.size >= 7) {
                CameraControl(
                    parts[0].toInt(), parts[1], parts[2].toInt(), parts[3].toInt(),
                    parts[4].toInt(), parts[5].toInt(), parts[6].toInt()
                )
            } else {
                null
            }
        }
        if (controls.isEmpty()) {
            updateStatus("No V4L2 controls available")
            return
        }
        val container = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL }
        for (control in controls) {
            val offset = control.min
            val step = maxOf(1, control.step)
            val span = maxOf(1, (control.max - offset) / step)
            val valueLabel = TextView(this).apply {
                text = "${control.name}: ${control.value} (${control.min}..${control.max})"
            }
            val seekBar = SeekBar(this).apply {
                max = span
                progress = ((control.value - offset) / step).coerceIn(0, span)
            }
            seekBar.setOnSeekBarChangeListener(object : SeekBar.OnSeekBarChangeListener {
                override fun onProgressChanged(bar: SeekBar?, progress: Int, fromUser: Boolean) {
                    if (!fromUser) return
                    val value = minOf(control.max, offset + progress * step)
                    valueLabel.text = "${control.name}: $value (${control.min}..${control.max})"
                }

                override fun onStartTrackingTouch(bar: SeekBar?) = Unit

                override fun onStopTrackingTouch(bar: SeekBar?) {
                    val value = minOf(control.max, offset + (bar?.progress ?: 0) * step)
                    Thread {
                        val result = service.setControl(control.id, value)
                        if (result == 0) {
                            updateStatus("${control.name}=$value")
                        } else {
                            updateStatus("Set ${control.name} failed: $result")
                        }
                    }.start()
                }
            })
            container.addView(valueLabel)
            container.addView(seekBar)
        }
        val scroll = ScrollView(this).apply { addView(container) }
        AlertDialog.Builder(this)
            .setTitle("Camera settings")
            .setView(scroll)
            .setPositiveButton("Close", null)
            .show()
    }

    private fun refreshStatus() {
        val service = captureService ?: return
        val raw = try {
            service.getStatus()
        } catch (exception: Exception) {
            return
        }
        val parts = raw.split("|")
        if (parts.size < 10) {
            return
        }
        val device = parts[1]
        val format = parts[2]
        val previewFrames = parts[3]
        val recordedFrames = parts[4]
        val recording = parts[5] == "1"
        val elapsedMs = parts[6].toLongOrNull() ?: 0L
        val outputName = parts[7].substringAfterLast('/')
        val dropped = parts[8]
        val error = parts[9]
        connected = parts[0] == "connected"
        if (!recording && recordedFrames != "0" && outputName.isNotEmpty()) {
            lastRecording = "Saved $outputName ($recordedFrames frames, drop $dropped)"
        }
        val load = try {
            service.getLoad()
        } catch (exception: Exception) {
            ""
        }
        if (load.isNotEmpty()) {
            val values = load.split("|")
            if (values.size >= 7) {
                lastLoad = "CPU ${values[0]}% (app ${values[1]}%) | MEM ${values[3]}% | " +
                           "GPU ${values[5]}%@${values[6]}MHz | ${values[4]}C"
            }
        }
        val seconds = elapsedMs / 1000
        binding.statusText.text = when {
            error.isNotEmpty() -> "Camera error: $error"
            connecting -> "Connecting camera..."
            !connected -> "Camera disconnected - tap Connect"
            recording -> String.format(
                "REC %02d:%02d | %s frames | drop %s | %s\n%s",
                seconds / 60, seconds % 60, recordedFrames, dropped, outputName, lastLoad
            )
            else -> "Camera ready | $device | $format | live $previewFrames frames | " +
                    "drop $dropped\n$lastRecording\n$lastLoad"
        }
        binding.dumpButton.isEnabled = connected && !recording
        binding.stopButton.isEnabled = connected && recording
        binding.connectButton.isEnabled = !connected
    }

    private fun updateStatus(message: String) {
        handler.post { binding.statusText.text = message }
    }

    companion object {
        const val ACTION_CONNECT = "com.syameimarukoa.pscam_recorder.CONNECT"
        const val ACTION_STOP = "com.syameimarukoa.pscam_recorder.STOP"
        const val ACTION_GET_STATUS = "com.syameimarukoa.pscam_recorder.GET_STATUS"
        const val ACTION_GET_CONTROLS = "com.syameimarukoa.pscam_recorder.GET_CONTROLS"
        const val ACTION_SET_CONTROL = "com.syameimarukoa.pscam_recorder.SET_CONTROL"
    }
}
