package com.syameimarukoa.pscam_recorder

import android.Manifest
import android.content.BroadcastReceiver
import android.content.ComponentName
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.content.ServiceConnection
import android.content.pm.PackageManager
import android.content.res.Configuration
import android.media.MediaCodec
import android.media.MediaScannerConnection
import android.media.MediaCodecList
import android.media.MediaFormat
import android.os.Build
import android.os.Bundle
import android.text.InputType
import android.os.Handler
import android.os.IBinder
import android.os.Looper
import android.os.Environment
import android.os.SystemClock
import android.view.Surface
import android.view.WindowManager
import android.view.SurfaceHolder
import android.view.View
import android.widget.Toast
import android.widget.AdapterView
import android.widget.LinearLayout
import android.widget.ScrollView
import android.widget.TextView
import kotlin.math.log10
import androidx.appcompat.app.AppCompatActivity
import androidx.appcompat.app.AppCompatDelegate
import androidx.constraintlayout.widget.ConstraintLayout
import androidx.core.app.ActivityCompat
import androidx.core.content.ContextCompat
import androidx.core.content.edit
import androidx.core.view.WindowCompat
import androidx.core.view.WindowInsetsCompat
import androidx.core.view.WindowInsetsControllerCompat
import com.google.android.material.button.MaterialButton
import com.google.android.material.button.MaterialButtonToggleGroup
import com.google.android.material.dialog.MaterialAlertDialogBuilder
import com.google.android.material.slider.Slider
import com.google.android.material.textfield.MaterialAutoCompleteTextView
import com.google.android.material.textfield.TextInputLayout
import com.syameimarukoa.pscam_recorder.databinding.ActivityMainBinding
import com.topjohnwu.superuser.ipc.RootService
import java.io.File
import java.net.HttpURLConnection
import java.net.URL
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale

class MainActivity : AppCompatActivity() {

    private lateinit var binding: ActivityMainBinding
    private val handler = Handler(Looper.getMainLooper())
    private var mode = 0
    private var fullscreen = false
    private var previewMode = 0
    private var lastPreviewTap = 0L
    private var currentOutput: File? = null
    private var recordingActive = false
    private var pendingThemeChange = false
    private var backPressedAt = 0L
    private var reconnectCameraOnBind = false
    private var zeroFrameSince = 0L
    private var connected = false
    private var connecting = false
    private var lastRecording = ""
    private var lastLoad = ""
    private var lastControlMessage = ""
    private var controlMessageUntil = 0L
    private var lastPreviewModeMessage = ""
    private var previewModeMessageUntil = 0L
    private var captureService: ICaptureService? = null
    private var pendingSurface: Surface? = null

    private val statusRunnable = object : Runnable {
        override fun run() {
            refreshStatus()
            handler.postDelayed(this, 100)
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
                Thread {
                    applyPreviewMode()
                    captureService?.setPreviewSurface(surface)
                }.start()
            }
            updateStatus("ルートサービスに接続しました")
            if (reconnectCameraOnBind) {
                reconnectCameraOnBind = false
                handler.postDelayed({ Thread { connectCamera() }.start() }, 2000)
            }
        }

        override fun onServiceDisconnected(name: ComponentName?) {
            reconnectCameraOnBind = connected || reconnectCameraOnBind
            captureService = null
            connected = false
            updateStatus(getString(R.string.status_root_disconnected))
            handler.postDelayed({
                RootService.bind(Intent(this@MainActivity, RootCaptureService::class.java), connection)
            }, 1000)
        }
    }

    private fun applyPreviewMode() {
        val target = previewMode
        val landscape =
            resources.configuration.screenWidthDp > resources.configuration.screenHeightDp
        val highRate = fullscreen && !landscape
        Thread { captureService?.setPreviewMode(target, highRate) }.start()
    }

    private fun toggleFullscreen() {
        fullscreen = !fullscreen
        val visibility = if (fullscreen) View.GONE else View.VISIBLE
        for (view in listOf(
            binding.modeGroup, binding.fullscreenButton,
            binding.themeButton, binding.settingsButton, binding.connectButton,
            binding.dumpButton, binding.stopButton
        )) {
            view.visibility = visibility
        }
        binding.statusText.visibility = if (fullscreen) View.GONE else View.VISIBLE
        updatePreviewLayout()
        WindowCompat.setDecorFitsSystemWindows(window, !fullscreen)
        WindowInsetsControllerCompat(window, window.decorView).let { controller ->
            if (fullscreen) {
                controller.hide(WindowInsetsCompat.Type.systemBars())
                controller.systemBarsBehavior =
                    WindowInsetsControllerCompat.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE
            } else {
                controller.show(WindowInsetsCompat.Type.systemBars())
            }
        }
        applyPreviewMode()
        if (!fullscreen) {
            lastPreviewModeMessage = getString(
                R.string.status_preview_mode,
                getString(R.string.preview_fullscreen_off)
            )
            previewModeMessageUntil = SystemClock.elapsedRealtime() + 1500L
            updateStatus(lastPreviewModeMessage)
        }
    }

    private fun updatePreviewLayout() {
        val params = binding.previewView.layoutParams as ConstraintLayout.LayoutParams
        val landscape =
            resources.configuration.screenWidthDp > resources.configuration.screenHeightDp
        params.dimensionRatio = when {
            previewMode != 0 && (fullscreen || landscape) -> "H,1.6:1"
            mode == 2 -> "H,3.3333:1"
            else -> "H,3.2:1"
        }
        params.width = if (landscape) 0 else ConstraintLayout.LayoutParams.MATCH_PARENT
        params.height = 0
        if (fullscreen || landscape) {
            params.topToTop = ConstraintLayout.LayoutParams.PARENT_ID
            params.bottomToBottom = ConstraintLayout.LayoutParams.PARENT_ID
            params.topToBottom = ConstraintLayout.LayoutParams.UNSET
            params.bottomToTop = ConstraintLayout.LayoutParams.UNSET
            params.verticalBias = 0.5f
        } else {
            params.topToTop = ConstraintLayout.LayoutParams.UNSET
            params.bottomToBottom = ConstraintLayout.LayoutParams.UNSET
            params.topToBottom = R.id.mode_group
            params.bottomToTop = R.id.fullscreen_button
        }
        binding.previewView.layoutParams = params
    }

    private fun scanExistingRecordings() {
        val directory = File(Environment.getExternalStorageDirectory(), "DCIM/PSCamera")
        val files = directory.listFiles { _, name ->
            name.startsWith("PS3D_") && name.endsWith(".mp4")
        } ?: return
        if (files.isEmpty()) return
        val paths = files.map { it.absolutePath }.toTypedArray()
        val mimeTypes = Array(paths.size) { "video/mp4" }
        MediaScannerConnection.scanFile(this, paths, mimeTypes, null)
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
                }
            }
            .setNegativeButton(getString(R.string.close), null)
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
                    captureService?.setPreviewMode(
                        previewMode,
                        fullscreen && resources.configuration.orientation !=
                            Configuration.ORIENTATION_LANDSCAPE
                    )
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
                R.id.mode0 -> 0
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

        binding.fullscreenButton.setOnClickListener { toggleFullscreen() }
        binding.previewView.setOnClickListener {
            val now = SystemClock.elapsedRealtime()
            if (now - lastPreviewTap < 300L) {
                lastPreviewTap = 0L
                val landscape =
                    resources.configuration.screenWidthDp > resources.configuration.screenHeightDp
                previewMode = if (landscape) 3 else 0
                applyPreviewMode()
                updatePreviewLayout()
                lastPreviewModeMessage = getString(
                    R.string.status_preview_mode,
                    getString(if (landscape) R.string.preview_overlap else R.string.preview_sbs)
                )
                previewModeMessageUntil = SystemClock.elapsedRealtime() + 1500L
                updateStatus(lastPreviewModeMessage)
                return@setOnClickListener
            }
            lastPreviewTap = now
            val landscape =
                resources.configuration.screenWidthDp > resources.configuration.screenHeightDp
            previewMode = if (landscape) {
                when (previewMode) {
                    3 -> 1
                    1 -> 2
                    else -> 3
                }
            } else {
                (previewMode + 1) % 5
            }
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
            updateStatus(lastPreviewModeMessage)
        }
        binding.themeButton.setOnClickListener { showThemeDialog() }
        binding.settingsButton.setOnClickListener { showCameraSettings() }
        binding.connectButton.setOnClickListener { Thread { connectCamera() }.start() }
        binding.dumpButton.setOnClickListener { startRecording() }
        binding.stopButton.setOnClickListener { stopRecording() }
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        applyTheme()
        super.onCreate(savedInstanceState)
        setupUi()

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

        if (resources.configuration.screenWidthDp > resources.configuration.screenHeightDp) {
            fullscreen = true
            previewMode = 3
            binding.statusText.visibility = View.GONE
            WindowCompat.setDecorFitsSystemWindows(window, false)
            WindowInsetsControllerCompat(window, window.decorView).let { controller ->
                controller.hide(WindowInsetsCompat.Type.systemBars())
                controller.systemBarsBehavior =
                    WindowInsetsControllerCompat.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE
            }
            applyPreviewMode()
            updatePreviewLayout()
        }
        scanExistingRecordings()
        updateStatus("ルートサービスに接続中...")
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

    override fun onConfigurationChanged(newConfig: Configuration) {
        super.onConfigurationChanged(newConfig)
        val landscape = newConfig.screenWidthDp > newConfig.screenHeightDp
        fullscreen = landscape
        binding.statusText.visibility = if (landscape) View.GONE else View.VISIBLE
        if (landscape) previewMode = 3
        WindowCompat.setDecorFitsSystemWindows(window, !landscape)
        WindowInsetsControllerCompat(window, window.decorView).let { controller ->
            if (landscape) {
                controller.hide(WindowInsetsCompat.Type.systemBars())
                controller.systemBarsBehavior =
                    WindowInsetsControllerCompat.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE
            } else {
                controller.show(WindowInsetsCompat.Type.systemBars())
            }
        }
        setupUi()
        val attrs = intArrayOf(android.R.attr.windowBackground)
        val styled = obtainStyledAttributes(attrs)
        window.setBackgroundDrawable(styled.getDrawable(0))
        styled.recycle()
        updatePreviewLayout()
        applyPreviewMode()
    }

    override fun onBackPressed() {
        val decor = window.decorView
        val landscape = decor.width > decor.height
        if (fullscreen && !landscape) {
            toggleFullscreen()
            return
        }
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
        val result = try {
            service.connectCamera(mode)
        } catch (exception: Exception) {
            connecting = false
            updateStatus(getString(R.string.status_camera_ipc_fail, exception.message ?: ""))
            return
        }
        connecting = false
        connected = result == 0
        if (!connected) {
            updateStatus(getString(R.string.status_connect_fail, result))
            return
        }
        val preference = getSharedPreferences("settings", MODE_PRIVATE)
        val saved = preference.all.filterKeys { it.startsWith("control_") }
        if (saved.isNotEmpty()) {
            Thread {
                for ((key, value) in saved) {
                    if (value is Int) {
                        service.setControl(key.removePrefix("control_").toInt(), value)
                    }
                }
            }.start()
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
        val timestamp = SimpleDateFormat("yyyyMMdd_HHmmss", Locale.getDefault()).format(Date())
        val directory = File(Environment.getExternalStorageDirectory(), "DCIM/PSCamera")
        val output = File(directory, "PS3D_$timestamp.mp4")
        currentOutput = output
        val result = try {
            service.startRecording(output.absolutePath)
        } catch (exception: Exception) {
            updateStatus(getString(R.string.status_record_ipc_fail, exception.message ?: ""))
            return
        }
        if (result != 0) {
            updateStatus(getString(R.string.status_record_fail, result))
        } else {
            updateStatus("録画を開始しました: ${output.name}")
        }
    }

    private fun stopRecording() {
        val service = captureService ?: run {
            updateStatus(getString(R.string.status_root_not_connected))
            return
        }
        try {
            service.stopRecording()
        } catch (exception: Exception) {
            updateStatus(getString(R.string.status_stop_ipc_fail, exception.message ?: ""))
            return
        }
        updateStatus(getString(R.string.status_finalizing))
        currentOutput?.let { output ->
            MediaScannerConnection.scanFile(
                this, arrayOf(output.absolutePath), arrayOf("video/mp4"), null
            )
        }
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
            updateStatus(getString(R.string.status_root_not_connected))
            return
        }
        val raw = try {
            service.getControls()
        } catch (exception: Exception) {
            updateStatus(getString(R.string.status_get_controls_fail, exception.message ?: ""))
            return
        }
        android.util.Log.i("PSCamRecorder", "controls=$raw")
        updateStatus("コントロール: ${raw.length}文字")
    }

    private fun setControl(id: Int, value: Int) {
        val service = captureService ?: run {
            updateStatus(getString(R.string.status_root_not_connected))
            return
        }
        val result = try {
            service.setControl(id, value)
        } catch (exception: Exception) {
            updateStatus("設定失敗: ${exception.message}")
            return
        }
        updateStatus("設定 $id = $value (結果 $result)")
    }

    private fun translateControlName(name: String): String = when (name) {
        "Brightness" -> "明るさ"
        "Contrast" -> "コントラスト"
        "Saturation" -> "彩度"
        "Hue" -> "色相"
        "White Balance Temperature, Auto" -> "ホワイトバランス（オート）"
        "Gain" -> "ゲイン"
        "Power Line Frequency" -> "フリッカー防止"
        "White Balance Temperature" -> "ホワイトバランス温度"
        "Sharpness" -> "シャープネス"
        "Exposure, Auto" -> "露出（オート）"
        "Exposure (Absolute)" -> "露出（絶対値）"
        else -> name
    }

    private fun applyControl(service: ICaptureService, control: CameraControl, value: Int) {
        Thread {
            val result = try {
                service.setControl(control.id, value)
            } catch (exception: Exception) {
                updateStatus("設定失敗: ${exception.message}")
                return@Thread
            }
            val name = translateControlName(control.name)
            lastControlMessage = if (result == 0) {
                getString(R.string.status_control_set, name, value)
            } else {
                getString(R.string.status_control_fail, name, result)
            }
            controlMessageUntil = SystemClock.elapsedRealtime() + 2000
            if (result == 0) {
                getSharedPreferences("settings", MODE_PRIVATE).edit {
                    putInt("control_${control.id}", value)
                }
            }
            updateStatus(lastControlMessage)
        }.start()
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
            updateStatus(getString(R.string.status_root_not_connected))
            return
        }
        val raw = try {
            service.getControls()
        } catch (exception: Exception) {
            updateStatus(getString(R.string.status_get_controls_fail, exception.message ?: ""))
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
            updateStatus(getString(R.string.status_no_controls))
            return
        }
        val container = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(16, 8, 16, 8)
        }
        for (control in controls.filter { it.name != "Exposure (Absolute)" }) {
            val name = translateControlName(control.name)
            val unit = if (control.name == "White Balance Temperature") " K" else ""
            val labelRow = LinearLayout(this).apply { orientation = LinearLayout.HORIZONTAL }
            val valueLabel = TextView(this).apply {
                text = getString(
                    R.string.control_value, name, control.value, unit,
                    control.min, control.max
                )
                textSize = 15f
                setPadding(8, 12, 8, 4)
                layoutParams = LinearLayout.LayoutParams(
                    0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f
                )
            }
            val resetButton = MaterialButton(this).apply {
                text = getString(R.string.default_value)
                textSize = 12f
                isAllCaps = false
                setOnClickListener { applyControl(service, control, control.default) }
            }
            labelRow.addView(valueLabel)
            labelRow.addView(resetButton)
            container.addView(labelRow)

            val dropdownValues = if (control.name == "Exposure, Auto") intArrayOf(0, 2) else null
            val dropdownEntries = when (control.name) {
                "Power Line Frequency" -> arrayOf(
                    getString(R.string.power_line_disabled),
                    getString(R.string.power_line_50),
                    getString(R.string.power_line_60)
                )
                "Exposure, Auto" -> arrayOf(
                    getString(R.string.auto), "シャッター優先"
                )
                "White Balance Temperature, Auto" -> arrayOf(
                    getString(R.string.manual), getString(R.string.auto)
                )
                else -> null
            }
            if (dropdownEntries != null) {
                val entries = dropdownEntries
                val initial = if (dropdownValues != null) {
                    dropdownValues.indexOf(control.value).coerceAtLeast(0)
                } else {
                    control.value.coerceIn(entries.indices)
                }
                valueLabel.text = getString(R.string.control_choice, name, entries[initial])
                val textLayout = TextInputLayout(
                    this, null,
                    com.google.android.material.R.attr.textInputOutlinedExposedDropdownMenuStyle
                )
                val adapter = object : android.widget.ArrayAdapter<String>(
                    this@MainActivity, android.R.layout.simple_list_item_1, entries
                ) {
                    override fun getFilter(): android.widget.Filter =
                        object : android.widget.Filter() {
                            override fun performFiltering(
                                constraint: CharSequence?
                            ): FilterResults = FilterResults().apply {
                                values = entries
                                count = entries.size
                            }
                            override fun publishResults(
                                constraint: CharSequence?, results: FilterResults?
                            ) {
                                notifyDataSetChanged()
                            }
                        }
                }
                val dropdown = MaterialAutoCompleteTextView(this).apply {
                    setAdapter(adapter)
                    setText(entries[initial], false)
                    inputType = InputType.TYPE_NULL
                    keyListener = null
                }
                textLayout.addView(dropdown)
                dropdown.onItemClickListener = AdapterView.OnItemClickListener { _, _, position, _ ->
                    valueLabel.text = getString(R.string.control_choice, name, entries[position])
                    applyControl(service, control, dropdownValues?.get(position) ?: position)
                }
                container.addView(textLayout)
            } else {
                val slider = Slider(this).apply {
                    valueFrom = control.min.toFloat()
                    valueTo = control.max.toFloat()
                    stepSize = maxOf(1, control.step).toFloat()
                    value = control.value.toFloat().coerceIn(valueFrom, valueTo)
                }
                slider.addOnChangeListener { _, value, fromUser ->
                    if (!fromUser) return@addOnChangeListener
                    valueLabel.text = getString(
                        R.string.control_value, name, value.toInt(), unit,
                        control.min, control.max
                    )
                }
                slider.addOnSliderTouchListener(object : Slider.OnSliderTouchListener {
                    override fun onStartTrackingTouch(slider: Slider) = Unit
                    override fun onStopTrackingTouch(slider: Slider) {
                        applyControl(service, control, slider.value.toInt())
                    }
                })
                container.addView(slider)
            }
        }
        val scroll = ScrollView(this).apply { addView(container) }
        MaterialAlertDialogBuilder(this)
            .setTitle(getString(R.string.settings_title))
            .setView(scroll)
            .setPositiveButton(getString(R.string.close), null)
            .show()
    }

    private fun refreshStatus() {
        if (SystemClock.elapsedRealtime() < previewModeMessageUntil) {
            if (fullscreen) binding.statusText.visibility = View.VISIBLE
            binding.statusText.text = lastPreviewModeMessage
            return
        }
        if (fullscreen && binding.statusText.visibility == View.VISIBLE) {
            binding.statusText.visibility = View.GONE
        }
        if (SystemClock.elapsedRealtime() < controlMessageUntil) {
            binding.statusText.text = lastControlMessage
            return
        }
        val service = captureService ?: return
        val raw = try {
            service.getStatus()
        } catch (exception: Exception) {
            return
        }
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
        val syncLabel = if (parts[12] == "1") {
            getString(R.string.sync_left)
        } else {
            getString(R.string.sync_both)
        }
        val exposureLabel = getString(
            R.string.status_exposure, syncLabel, parts[13], parts[14], parts[11]
        )
        val audioLevels = (0 until 4).map { index ->
            val rms = parts[15 + index].toIntOrNull() ?: 0
            val db = 20.0 * log10(rms.coerceAtLeast(1) / 32768.0)
            ((db + 60.0) * 100.0 / 60.0).toInt().coerceIn(0, 100)
        }
        binding.audioMeter1.progress = audioLevels[0]
        binding.audioMeter2.progress = audioLevels[1]
        binding.audioMeter3.progress = audioLevels[2]
        binding.audioMeter4.progress = audioLevels[3]
        val error = parts[19]
        connected = parts[0] == "connected"
        if (!recording && recordedFrames != "0" && outputName.isNotEmpty()) {
            lastRecording = getString(R.string.status_saved, outputName, recordedFrames)
        }
        val load = try {
            service.getLoad()
        } catch (exception: Exception) {
            ""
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
        if (connected && previewFrames == "0" && zeroFrameSince == 0L) {
            zeroFrameSince = now
        } else if (!connected || previewFrames != "0") {
            zeroFrameSince = 0L
        }
        val stalled = zeroFrameSince != 0L && now - zeroFrameSince > 3000L
        val seconds = elapsedMs / 1000
        binding.statusText.text = when {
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
                recordedFrames, droppedCapture, droppedEncode,
                outputName, exposureLabel
            ) + "\n" + lastLoad
            previewFrames == "0" -> getString(R.string.status_opening)
            else -> getString(
                R.string.status_ready, device, format, previewFrames,
                droppedCapture, droppedEncode, exposureLabel
            ) + "\n" + lastRecording + "\n" + lastLoad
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

    companion object {
        const val ACTION_CONNECT = "com.syameimarukoa.pscam_recorder.CONNECT"
        const val ACTION_STOP = "com.syameimarukoa.pscam_recorder.STOP"
        const val ACTION_GET_STATUS = "com.syameimarukoa.pscam_recorder.GET_STATUS"
        const val ACTION_GET_CONTROLS = "com.syameimarukoa.pscam_recorder.GET_CONTROLS"
        const val ACTION_SET_CONTROL = "com.syameimarukoa.pscam_recorder.SET_CONTROL"
    }
}
