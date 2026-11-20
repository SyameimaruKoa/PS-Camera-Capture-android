package com.syameimarukoa.pscam_recorder

object NativeBridge {

    init {
        System.loadLibrary("pscam_jni")
    }

    external fun nativeVersion(): String
    external fun openBoot(fd: Int): Int
    external fun verifyFirmware(path: String): Int
    external fun uploadFirmware(path: String): Int
    external fun closeUsb()
    external fun openRunning(fd: Int): Int
    external fun startDump(path: String, mode: Int, byteLimit: Long): Int
    external fun stopDump()
    external fun dumpedBytes(): Long
    external fun isStreaming(): Boolean
}
