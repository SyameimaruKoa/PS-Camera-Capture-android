package com.syameimarukoa.pscam_recorder

object NativeBridge {

    init {
        System.loadLibrary("pscam_jni")
    }

    external fun nativeVersion(): String
}
