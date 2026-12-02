package com.syameimarukoa.pscam_recorder

import android.content.ComponentName
import android.content.Intent
import android.content.ServiceConnection
import android.content.res.Configuration
import android.media.MediaScannerConnection
import android.provider.MediaStore
import android.os.Build
import android.os.Bundle
import android.os.Environment
import android.os.Handler
import android.os.IBinder
import android.os.Looper
import android.os.SystemClock
import android.view.Surface
import android.view.View
import android.view.WindowManager
import android.view.SurfaceHolder
import android.widget.LinearLayout
import android.widget.RadioGroup
import android.widget.ScrollView
import android.widget.TextView
import android.widget.Toast
import kotlin.math.log10
import androidx.appcompat.app.AppCompatActivity
import androidx.appcompat.app.AppCompatDelegate
import androidx.constraintlayout.widget.ConstraintLayout
import androidx.core.content.ContextCompat
import androidx.core.content.edit
import com.google.android.material.button.MaterialButtonToggleGroup
import com.google.android.material.color.DynamicColors
import com.google.android.material.dialog.MaterialAlertDialogBuilder
import com.google.android.material.materialswitch.MaterialSwitch
import com.google.android.material.radiobutton.MaterialRadioButton
import com.google.android.material.slider.Slider
import com.syameimarukoa.pscam_recorder.databinding.ActivityMainBinding
import com.topjohnwu.superuser.ipc.RootService
import java.io.File
import java.net.HttpURLConnection
import java.net.URL
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale
import java.util.concurrent.Executors

class MainActivity : AppCompatActivity() {

    private lateinit var binding: ActivityMainBinding
    private val handler = Handler(Looper.getMainLooper())
    private var mode = 0
    private var previewMode = 0
    private var previousPreviewMode = 0
    private var lastPreviewTap = 0L
    private var currentOutput: File? = null
    private var recordingActive = false
    private var pendingThemeChange = false
    private var backPressedAt = 0L
    private var reconnectCameraOnBind = false
    private var zeroFrameSince = 0L
    private var lastFrameCount = -1L
    private var recovering = false
    private var connected = false
    private var connecting = false
    private var lastRecording = ""
    private var lastLoad = ""
    private var lastPreviewModeMessage = ""
    private var previewModeMessageUntil = 0L
    private var captureService: ICaptureService? = null
    private var pendingSurface: Surface? = null

    private val statusExecutor = Executors.newSingleThreadExecutor()

    private val statusRunnable = object : Runnable {
        override fun run() {
            statusExecutor.execute { fetchStatus() }
            handler.postDelayed(this, 100)
        }
    }

    private val firmwareUrl =
        "https://raw.githubusercontent.com/psxdev/OrbisEyeCam/master/bin/firmware.bin"

    private val connection: ServiceConnection = object : ServiceConnection {
        override fun onServiceConnected(name: ComponentName?, service: IBinder?) {
            captureService = ICaptureService.Stub.asInterface(service)
            pendingSurface?.let { surface ->
                Thread {
                    applyPreviewMode()
                    captureService?.setPreviewSurface(surface)
                }.start()
            }
            updateStatus("ルートサービスに接続しました")
            applyImagingSettings()
            if (reconnectCameraOnBind) {
                reconnectCameraOnBind = false
                handler.postDelayed({ Thread { connectCamera() }.start() }, 6000)
            }
        }

        override fun onServiceDisconnected(name: ComponentName?) {
            reconnectCameraOnBind = connected || reconnectCameraOnBind
            captureService = null
            updateStatus(getString(R.string.status_root_disconnected))
            handler.postDelayed({
                RootService.bind(Intent(this@MainActivity, RootCaptureService::class.java), connection)
            }, 1000)
        }
    }

    private fun applyPreviewMode() {
        Thread { captureService?.setPreviewMode(previewMode, false) }.start()
    }

    private fun applyImagingSettings() {
        val preference = getSharedPreferences("settings", MODE_PRIVATE)
        Thread {
            captureService?.setImaging(
                preference.getInt("imaging_wbAuto", 1),
                preference.getInt("imaging_wbTemp", 4600),
                preference.getInt("imaging_powerLine", 1),
                preference.getInt("imaging_videoGain", 0),
                preference.getInt("imaging_micAuto", 1),
                preference.getInt("imaging_micGain", 4)
            )
        }.start()
    }

    private fun updatePreviewLayout() {
        val preview = binding.previewView
        if (binding.root.height <= 0) {
            preview.post { updatePreviewLayout() }
            return
        }
        val params = preview.layoutParams as ConstraintLayout.LayoutParams
        val landscape =
            resources.configuration.screenWidthDp > resources.configuration.screenHeightDp
        val ratio = when {
            previewMode != 0 -> 1.6f
            mode == 2 -> 3.3333f
            else -> 3.2f
        }
        val ratioText = "H,$ratio:1"
        if (params.dimensionRatio != ratioText) {
            params.dimensionRatio = ratioText
        }
        params.height = 0
        if (landscape) {
            params.width = 0
            params.topToTop = ConstraintLayout.LayoutParams.PARENT_ID
            params.bottomToBottom = ConstraintLayout.LayoutParams.PARENT_ID
            params.topToBottom = ConstraintLayout.LayoutParams.UNSET
            params.bottomToTop = ConstraintLayout.LayoutParams.UNSET
            params.verticalBias = 0.5f
            preview.layoutParams = params
            return
        }
        params.topToTop = ConstraintLayout.LayoutParams.UNSET
        params.bottomToBottom = ConstraintLayout.LayoutParams.UNSET
        params.topToBottom = R.id.mode_group
        params.bottomToTop = ConstraintLayout.LayoutParams.UNSET
        val density = resources.displayMetrics.density
        val availableWidth = binding.root.width - (24 * density).toInt() * 2
        val heightLimit = if (previewMode != 0) 0.18f else 0.34f
        val maxWidth = (binding.root.height * heightLimit * ratio).toInt()
        params.width = minOf(availableWidth, maxOf(1, maxWidth))
        preview.layoutParams = params
        val stopParams = binding.stopButton.layoutParams as ConstraintLayout.LayoutParams
        stopParams.bottomToBottom = ConstraintLayout.LayoutParams.PARENT_ID
        binding.stopButton.layoutParams = stopParams
    }

    private fun scanExistingRecordings() {
        try {
            val projection = arrayOf(MediaStore.Video.Media.DATA)
            val selection = "${MediaStore.Video.Media.DATA} LIKE ?"
            contentResolver.query(
                MediaStore.Video.Media.EXTERNAL_CONTENT_URI,
                projection, selection, arrayOf("%/DCIM/PSCamera/PS3D_%.mp4"), null
            )?.use { cursor ->
                val column = cursor.getColumnIndexOrThrow(MediaStore.Video.Media.DATA)
                val paths = mutableListOf<String>()
                while (cursor.moveToNext()) {
                    cursor.getString(column)?.let { paths.add(it) }
                }
                if (paths.isNotEmpty()) {
                    MediaScannerConnection.scanFile(
                        this, paths.toTypedArray(), Array(paths.size) { "video/mp4" }, null
                    )
                }
            }
        } catch (exception: Exception) {
            android.util.Log.i("PSCamRecorder", "scanExistingRecordings: ${exception.message}")
        }
    }

    private fun applyTheme() {
        val preference = getSharedPreferences("settings", MODE_PRIVATE)
        val theme = preference.getString("theme", "auto") ?: "auto"
        val mode = when (theme) {
            "light" -> AppCompatDelegate.MODE_NIGHT_NO
            "dark", "oled" -> AppCompatDelegate.MODE_NIGHT_YES
            else -> AppCompatDelegate.MODE_NIGHT_FOLLOW_SYSTEM
        }
        if (theme == "oled") {
            setTheme(R.style.Theme_PSCamRecorder_OLED)
        } else {
            setTheme(R.style.Theme_PSCamRecorder)
            DynamicColors.applyToActivityIfAvailable(this)
        }
        delegate.localNightMode = mode
    }

    private fun showThemeDialog() {
        val preference = getSharedPreferences("settings", MODE_PRIVATE)
        val current = preference.getString("theme", "auto") ?: "auto"
        val entries = arrayOf("ライト", "ダーク", "OLED（純黒）", "オート（システムに従う）")
        val values = arrayOf("light", "dark", "oled", "auto")
        val selected = values.indexOf(current).coerceAtLeast(0)
        MaterialAlertDialogBuilder(this)
            .setTitle(getString(R.string.theme_title))
            .setSingleChoiceItems(entries, selected) { dialog, which ->
                preference.edit { putString("theme", values[which]) }
                dialog.dismiss()
                if (recordingActive) {
                    pendingThemeChange = true
                    Toast.makeText(
                        this, "録画終了後にテーマを適用します", Toast.LENGTH_SHORT
                    ).show()
                } else {
                    applyTheme()
                    recreate()
                }
            }
            .setNegativeButton(getString(R.string.close), null)
            .show()
    }

    private fun showImagingDialog() {
        val preference = getSharedPreferences("settings", MODE_PRIVATE)
        var wbAuto = preference.getInt("imaging_wbAuto", 1)
        var wbTemp = preference.getInt("imaging_wbTemp", 4600)
        var powerLine = preference.getInt("imaging_powerLine", 1)
        var videoGain = preference.getInt("imaging_videoGain", 0)
        var micAuto = preference.getInt("imaging_micAuto", 1)
        var micGain = preference.getInt("imaging_micGain", 4)

        val container = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(48, 24, 48, 24)
        }

        fun addLabel(text: String): TextView {
            val label = TextView(this).apply {
                this.text = text
                textSize = 15f
                setPadding(0, 16, 0, 4)
            }
            container.addView(label)
            return label
        }

        fun seek(from: Int, to: Int, progress: Int, onChange: (Int) -> Unit): Slider {
            val bar = Slider(this).apply {
                valueFrom = from.toFloat()
                valueTo = to.toFloat()
                stepSize = 1f
                value = progress.coerceIn(from, to).toFloat()
            }
            bar.addOnChangeListener { _, value, fromUser ->
                if (fromUser) {
                    onChange(value.toInt())
                }
            }
            container.addView(bar)
            return bar
        }

        addLabel(getString(R.string.wb_mode))
        val wbGroup = RadioGroup(this).apply { orientation = RadioGroup.HORIZONTAL }
        val wbAutoButton = MaterialRadioButton(this).apply { text = getString(R.string.wb_auto) }
        val wbManualButton = MaterialRadioButton(this).apply { text = getString(R.string.wb_manual) }
        wbGroup.addView(wbAutoButton)
        wbGroup.addView(wbManualButton)
        container.addView(wbGroup)
        wbGroup.check(if (wbAuto == 1) wbAutoButton.id else wbManualButton.id)

        val tempLabel = addLabel(getString(R.string.wb_temperature, wbTemp))
        val tempSeek = seek(2800, 6500, wbTemp) { value ->
            wbTemp = value + 2800
            tempLabel.text = getString(R.string.wb_temperature, wbTemp)
        }
        tempSeek.isEnabled = wbAuto == 0
        wbGroup.setOnCheckedChangeListener { _, checkedId ->
            wbAuto = if (checkedId == wbAutoButton.id) 1 else 0
            tempSeek.isEnabled = wbAuto == 0
        }

        addLabel(getString(R.string.anti_flicker))
        val flickerGroup = RadioGroup(this).apply { orientation = RadioGroup.HORIZONTAL }
        val flickerButtons = listOf(
            MaterialRadioButton(this).apply { text = getString(R.string.flicker_off) },
            MaterialRadioButton(this).apply { text = getString(R.string.flicker_50) },
            MaterialRadioButton(this).apply { text = getString(R.string.flicker_60) }
        )
        flickerButtons.forEach { flickerGroup.addView(it) }
        container.addView(flickerGroup)
        var selectedFlicker = powerLine.coerceIn(0, 2)
        flickerGroup.check(flickerButtons[selectedFlicker].id)
        flickerGroup.setOnCheckedChangeListener { _, checkedId ->
            selectedFlicker = flickerButtons.indexOfFirst { it.id == checkedId }.coerceIn(0, 2)
        }

        val gainLabel = addLabel(getString(R.string.video_gain, videoGain))
        seek(0, 8, videoGain) { value ->
            videoGain = value
            gainLabel.text = getString(R.string.video_gain, videoGain)
        }

        val micAutoSwitch = MaterialSwitch(this).apply {
            text = getString(R.string.mic_auto)
            isChecked = micAuto == 1
        }
        container.addView(micAutoSwitch)
        val micLabel = addLabel(getString(R.string.mic_gain, micGain))
        val micSeek = seek(0, 7, micGain) { value ->
            micGain = value
            micLabel.text = getString(R.string.mic_gain, micGain)
        }
        micSeek.isEnabled = micAuto == 0
        micAutoSwitch.setOnCheckedChangeListener { _, checked ->
            micAuto = if (checked) 1 else 0
            micSeek.isEnabled = micAuto == 0
        }

        MaterialAlertDialogBuilder(this)
            .setTitle(getString(R.string.imaging_title))
            .setView(ScrollView(this).apply { addView(container) })
            .setPositiveButton(getString(R.string.close), null)
            .setOnDismissListener {
                powerLine = selectedFlicker
                preference.edit {
                    putInt("imaging_wbAuto", wbAuto)
                    putInt("imaging_wbTemp", wbTemp)
                    putInt("imaging_powerLine", powerLine)
                    putInt("imaging_videoGain", videoGain)
                    putInt("imaging_micAuto", micAuto)
                    putInt("imaging_micGain", micGain)
                }
                Thread {
                    captureService?.setImaging(
                        wbAuto, wbTemp, powerLine, videoGain, micAuto, micGain
                    )
                }.start()
            }
            .show()
    }

    private fun setupUi() {
        binding = ActivityMainBinding.inflate(layoutInflater)
        setContentView(binding.root)
        updatePreviewLayout()

        binding.previewView.holder.addCallback(object : SurfaceHolder.Callback {
            override fun surfaceCreated(holder: SurfaceHolder) {
                pendingSurface = holder.surface
                val refreshRate = window.decorView.display?.refreshRate ?: 60f
                if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
                    holder.surface.setFrameRate(
                        minOf(120f, refreshRate),
                        Surface.FRAME_RATE_COMPATIBILITY_FIXED_SOURCE
                    )
                }
                Thread {
                    captureService?.setPreviewMode(previewMode, false)
                    captureService?.setPreviewSurface(pendingSurface)
                }.start()
            }

            override fun surfaceChanged(
                holder: SurfaceHolder, format: Int, width: Int, height: Int
            ) = Unit

            override fun surfaceDestroyed(holder: SurfaceHolder) {
                pendingSurface = null
            }
        })

        binding.modeGroup.addOnButtonCheckedListener { _: MaterialButtonToggleGroup, _, isChecked ->
            if (!isChecked) return@addOnButtonCheckedListener
            mode = when (binding.modeGroup.checkedButtonId) {
                R.id.mode1 -> 1
                R.id.mode2 -> 2
                else -> 0
            }
            updateStatus(getString(R.string.status_mode_selected, mode))
            updatePreviewLayout()
            if (connected) {
                Thread {
                    captureService?.disconnectCamera()
                    connectCamera()
                }.start()
            }
        }

        binding.previewView.setOnClickListener {
            val now = SystemClock.elapsedRealtime()
            if (now - lastPreviewTap < 300L) {
                lastPreviewTap = 0L
                val restored = previousPreviewMode
                previousPreviewMode = previewMode
                previewMode = restored
                applyPreviewMode()
                updatePreviewLayout()
                previewModeMessageUntil = SystemClock.elapsedRealtime() + 1500L
                return@setOnClickListener
            }
            lastPreviewTap = now
            previousPreviewMode = previewMode
            previewMode = (previewMode + 1) % 5
            applyPreviewMode()
            updatePreviewLayout()
            lastPreviewModeMessage = getString(R.string.status_preview_mode, when (previewMode) {
                1 -> getString(R.string.preview_left)
                2 -> getString(R.string.preview_right)
                3 -> getString(R.string.preview_overlap)
                4 -> getString(R.string.preview_anaglyph)
                else -> getString(R.string.preview_sbs)
            })
            previewModeMessageUntil = SystemClock.elapsedRealtime() + 1500L
        }
        binding.themeButton.setOnClickListener { showThemeDialog() }
        binding.imagingButton.setOnClickListener { showImagingDialog() }
        binding.connectButton.setOnClickListener { Thread { connectCamera() }.start() }
        binding.dumpButton.setOnClickListener { startRecording() }
        binding.stopButton.setOnClickListener { stopRecording() }
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        applyTheme()
        super.onCreate(savedInstanceState)
        setupUi()

        RootService.bind(Intent(this, RootCaptureService::class.java), connection)

        if (resources.configuration.screenWidthDp > resources.configuration.screenHeightDp) {
            previewMode = 3
            applyPreviewMode()
            updatePreviewLayout()
        }
        scanExistingRecordings()
        updateStatus("ルートサービスに接続中...")
        handler.post(statusRunnable)
    }

    override fun onConfigurationChanged(newConfig: Configuration) {
        super.onConfigurationChanged(newConfig)
        setupUi()
        if (newConfig.orientation == Configuration.ORIENTATION_LANDSCAPE && previewMode == 0) {
            previewMode = 3
            applyPreviewMode()
        }
        val attrs = intArrayOf(android.R.attr.windowBackground)
        val styled = obtainStyledAttributes(attrs)
        window.setBackgroundDrawable(styled.getDrawable(0))
        styled.recycle()
        updatePreviewLayout()
    }

    override fun onBackPressed() {
        if (recordingActive) {
            stopRecording()
            handler.postDelayed({ finish() }, 500)
            return
        }
        val now = SystemClock.elapsedRealtime()
        if (now - backPressedAt < 2000L) {
            super.onBackPressed()
            return
        }
        backPressedAt = now
        Toast.makeText(this, getString(R.string.back_exit_hint), Toast.LENGTH_SHORT).show()
    }

    override fun onDestroy() {
        handler.removeCallbacks(statusRunnable)
        statusExecutor.shutdown()
        RootService.unbind(connection)
        super.onDestroy()
    }

    private fun connectCamera() {
        val service = captureService ?: run {
            updateStatus(getString(R.string.status_root_not_connected))
            return
        }
        connecting = true
        try {
            service.disconnectCamera()
        } catch (exception: Exception) {
            android.util.Log.i("PSCamRecorder", "disconnect before connect: ${exception.message}")
        }
        updateStatus(getString(R.string.status_firmware_check))
        val firmware = File(filesDir, "firmware.bin")
        if (!ensureFirmware(firmware)) {
            connecting = false
            updateStatus(getString(R.string.status_firmware_fail))
            return
        }
        val upload = try {
            service.uploadFirmware(firmware.absolutePath)
        } catch (exception: Exception) {
            connecting = false
            updateStatus(getString(R.string.status_firmware_ipc_fail, exception.message ?: ""))
            return
        }
        if (upload != 0 && upload != -4 && upload != -6) {
            connecting = false
            updateStatus(getString(R.string.status_firmware_upload_fail, upload))
            return
        }
        updateStatus(getString(R.string.status_opening))
        var result = -1
        for (attempt in 0 until 3) {
            try {
                result = service.connectCamera(mode)
            } catch (exception: Exception) {
                connecting = false
                updateStatus(getString(R.string.status_camera_ipc_fail, exception.message ?: ""))
                return
            }
            if (result != -3 || attempt == 2) {
                break
            }
            Thread.sleep(1500)
        }
        connecting = false
        if (result != 0) {
            updateStatus(getString(R.string.status_connect_fail, result))
        }
    }

    private fun startRecording() {
        val service = captureService ?: run {
            updateStatus(getString(R.string.status_root_not_connected))
            return
        }
        if (!connected) {
            updateStatus(getString(R.string.status_connect_first))
            return
        }
        Thread {
            val timestamp = SimpleDateFormat("yyyyMMdd_HHmmss", Locale.getDefault()).format(Date())
            val directory = File(Environment.getExternalStorageDirectory(), "DCIM/PSCamera")
            val output = File(directory, "PS3D_$timestamp.mp4")
            currentOutput = output
            val result = try {
                service.startRecording(output.absolutePath)
            } catch (exception: Exception) {
                updateStatus(getString(R.string.status_record_ipc_fail, exception.message ?: ""))
                return@Thread
            }
            if (result != 0) {
                updateStatus(getString(R.string.status_record_fail, result))
            } else {
                updateStatus("録画を開始しました: ${output.name}")
            }
        }.start()
    }

    private fun stopRecording() {
        val service = captureService ?: run {
            updateStatus(getString(R.string.status_root_not_connected))
            return
        }
        Thread {
            try {
                service.stopRecording()
            } catch (exception: Exception) {
                updateStatus(getString(R.string.status_stop_ipc_fail, exception.message ?: ""))
                return@Thread
            }
            updateStatus(getString(R.string.status_finalizing))
            val deadline = SystemClock.elapsedRealtime() + 10000L
            while (SystemClock.elapsedRealtime() < deadline) {
                val parts = try {
                    service.getStatus().split("|")
                } catch (exception: Exception) {
                    break
                }
                if (parts.size > 5 && parts[5] != "1") break
                Thread.sleep(100)
            }
            currentOutput?.let { output ->
                MediaScannerConnection.scanFile(
                    this@MainActivity, arrayOf(output.absolutePath), arrayOf("video/mp4"), null
                )
            }
        }.start()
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

    private fun refreshStatus() {
        fetchStatus()
    }

    private fun fetchStatus() {
        val service = captureService ?: return
        val raw = try {
            service.getStatus()
        } catch (exception: Exception) {
            return
        }
        val load = try {
            service.getLoad()
        } catch (exception: Exception) {
            ""
        }
        handler.post { renderStatus(raw, load) }
    }

    private fun renderStatus(raw: String, load: String) {
        val parts = raw.split("|")
        if (parts.size < 21) {
            return
        }
        val device = parts[1]
        val format = parts[2]
        val previewFrames = parts[3]
        val recordedFrames = parts[4]
        val recording = parts[5] == "1"
        val wasRecording = recordingActive
        recordingActive = recording
        if (wasRecording && !recording && pendingThemeChange) {
            pendingThemeChange = false
            applyTheme()
        }
        val elapsedMs = parts[6].toLongOrNull() ?: 0L
        val outputName = parts[7].substringAfterLast('/')
        val droppedCapture = parts[8]
        val droppedEncode = parts[9]
        val exposureLabel = getString(R.string.status_exposure, parts[10], parts[11], parts[12])
        val audioLevels = (0 until 4).map { index ->
            val rms = parts[13 + index].toIntOrNull() ?: 0
            val db = 20.0 * log10(rms.coerceAtLeast(1) / 32768.0)
            ((db + 60.0) * 100.0 / 60.0).toInt().coerceIn(0, 100)
        }
        binding.audioMeter1.progress = audioLevels[0]
        binding.audioMeter2.progress = audioLevels[1]
        binding.audioMeter3.progress = audioLevels[2]
        binding.audioMeter4.progress = audioLevels[3]
        val error = parts[20]
        val connectedMs = parts[17].toLongOrNull() ?: 0L
        val queueDrop = parts[18]
        val filledSamples = parts[19].toLongOrNull() ?: 0L
        val fps = format.substringAfterLast('@').toLongOrNull() ?: 0L
        val baseMs = if (recording) elapsedMs else connectedMs
        val expectedFrames = baseMs * fps / 1000L
        val actualFrames =
            (if (recording) recordedFrames else previewFrames).toLongOrNull() ?: 0L
        val dropPct = if (expectedFrames > 0) {
            ((expectedFrames - actualFrames).coerceAtLeast(0) * 100 / expectedFrames).toInt()
        } else {
            0
        }
        val metrics = listOfNotNull(
            if (expectedFrames > 0) {
                getString(R.string.status_drop_rate, actualFrames, expectedFrames, dropPct)
            } else {
                null
            },
            if (queueDrop != "0") getString(R.string.status_queue_drop, queueDrop) else null,
            if (filledSamples > 0) {
                getString(
                    R.string.status_audio_fill,
                    filledSamples,
                    filledSamples / 48000.0
                )
            } else {
                null
            }
        ).joinToString("\n")
        val metricsSuffix = if (metrics.isEmpty()) "" else "\n$metrics"
        connected = parts[0] == "connected"
        if (!recording && recordedFrames != "0" && outputName.isNotEmpty()) {
            lastRecording = getString(R.string.status_saved, outputName, recordedFrames)
        }
        if (load.isNotEmpty()) {
            val values = load.split("|")
            if (values.size >= 7) {
                lastLoad = getString(
                    R.string.load_cpu, values[0], values[1], values[3]
                ) + "\n" + getString(
                    R.string.load_gpu, values[5], values[6], values[4]
                )
            }
        }
        val now = SystemClock.elapsedRealtime()
        val frameCount = previewFrames.toLongOrNull() ?: 0L
        if (connected && frameCount == lastFrameCount && zeroFrameSince == 0L) {
            zeroFrameSince = now
        } else if (!connected || frameCount != lastFrameCount) {
            zeroFrameSince = 0L
        }
        lastFrameCount = frameCount
        val stalled = !recovering && connected && zeroFrameSince != 0L &&
            now - zeroFrameSince > 3000L
        if (stalled) {
            recovering = true
            Thread {
                connectCamera()
                recovering = false
            }.start()
        }
        val seconds = elapsedMs / 1000
        val statusBody = when {
            stalled -> getString(R.string.status_stream_stalled)
            error.isNotEmpty() -> getString(R.string.status_camera_error, error) +
                if (lastRecording.isNotEmpty()) {
                    "\n$lastRecording\n" + getString(R.string.status_reconnect_hint)
                } else {
                    ""
                }
            connecting -> getString(R.string.status_connecting)
            !connected -> getString(R.string.status_disconnected)
            recording -> getString(
                R.string.status_recording, seconds / 60, seconds % 60,
                recordedFrames, droppedCapture, droppedEncode, outputName, exposureLabel
            ) + metricsSuffix + "\n" + lastLoad
            previewFrames == "0" -> getString(R.string.status_opening)
            else -> getString(
                R.string.status_ready, device, format, previewFrames,
                droppedCapture, droppedEncode, exposureLabel
            ) + "\n" + lastRecording + metricsSuffix + "\n" + lastLoad
        }
        binding.statusText.text = if (SystemClock.elapsedRealtime() < previewModeMessageUntil) {
            "$statusBody\n$lastPreviewModeMessage"
        } else {
            statusBody
        }
        if (recording) {
            window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        } else {
            window.clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        }
        binding.dumpButton.isEnabled = connected && !recording
        binding.stopButton.isEnabled = connected && recording
        binding.connectButton.isEnabled = !connected
    }

    private fun updateStatus(message: String) {
        handler.post { binding.statusText.text = message }
    }
}
