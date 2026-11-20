package com.syameimarukoa.pscam_recorder

import android.os.Bundle
import androidx.appcompat.app.AppCompatActivity
import com.syameimarukoa.pscam_recorder.databinding.ActivityMainBinding

class MainActivity : AppCompatActivity() {

    private lateinit var binding: ActivityMainBinding

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        binding = ActivityMainBinding.inflate(layoutInflater)
        setContentView(binding.root)
        binding.statusText.text = getString(R.string.native_version, NativeBridge.nativeVersion())
    }
}
