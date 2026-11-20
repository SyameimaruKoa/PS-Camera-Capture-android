package com.syameimarukoa.pscam_recorder

import android.Manifest
import android.content.ComponentName
import android.content.Intent
import android.content.ServiceConnection
import android.content.pm.PackageManager
import android.graphics.SurfaceTexture
import android.os.Bundle
import android.os.Handler
import android.os.IBinder
import android.os.Looper
import android.view.Surface
import android.view.TextureView
import androidx.appcompat.app.AppCompatActivity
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
    private var captureService: ICaptureService? = null
    private var pendingSurface: Surface? = null

    private val firmwareUrl =
        "https://raw.githubusercontent.com/psxdev/OrbisEyeCam/master/bin/firmware.bin"

    private val connection = object : ServiceConnection {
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
            updateStatus("Root service disconnected")
        }
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        binding = ActivityMainBinding.inflate(layoutInflater)
        setContentView(binding.root)

        requestCameraPermissionIfNeeded()
        RootService.bind(Intent(this, RootCaptureService::class.java), connection)

        binding.previewView.surfaceTextureListener =
            object : TextureView.SurfaceTextureListener {
                override fun onSurfaceTextureAvailable(
                    texture: SurfaceTexture,
                    width: Int,
                    height: Int
                ) {
                    pendingSurface = Surface(texture)
                    Thread { captureService?.setPreviewSurface(pendingSurface) }.start()
                }

                override fun onSurfaceTextureSizeChanged(
                    texture: SurfaceTexture,
                    width: Int,
                    height: Int
                ) = Unit

                override fun onSurfaceTextureDestroyed(texture: SurfaceTexture): Boolean {
                    pendingSurface = null
                    Thread { captureService?.setPreviewSurface(null) }.start()
                    return true
                }

                override fun onSurfaceTextureUpdated(texture: SurfaceTexture) = Unit
            }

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

        binding.connectButton.setOnClickListener { Thread { connectCamera() }.start() }
        binding.dumpButton.setOnClickListener { Thread { dumpFrames() }.start() }
        binding.stopButton.setOnClickListener {
            updateStatus("Dump is synchronous; use the stop button after it finishes")
        }

        updateStatus("Binding root service...")
    }

    override fun onDestroy() {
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
        updateStatus("Ensuring firmware...")
        val firmware = File(filesDir, "firmware.bin")
        if (!ensureFirmware(firmware)) {
            updateStatus("Firmware download failed")
            return
        }
        val result = try {
            service.uploadFirmware(firmware.absolutePath)
        } catch (exception: Exception) {
            updateStatus("Firmware IPC failed: ${exception.message}")
            return
        }
        if (result == 0 || result == -4) {
            connected = true
            updateStatus("Camera ready, mode $mode (upload=$result)")
        } else {
            updateStatus("Firmware upload failed: $result")
        }
    }

    private fun dumpFrames() {
        val service = captureService ?: run {
            updateStatus("Root service not connected")
            return
        }
        if (!connected) {
            updateStatus("Connect camera first")
            return
        }
        val directory = getExternalFilesDir(null) ?: filesDir
        val output = File(directory, "capture_${mode}.mp4")
        val written = try {
            service.dumpFrames(output.absolutePath, mode, 60)
        } catch (exception: Exception) {
            updateStatus("Dump IPC failed: ${exception.message}")
            return
        }
        if (written < 0) {
            updateStatus("Dump failed: $written")
        } else {
            updateStatus("Dumped $written bytes to ${output.absolutePath}")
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

    private fun updateStatus(message: String) {
        handler.post { binding.statusText.text = message }
    }
}
