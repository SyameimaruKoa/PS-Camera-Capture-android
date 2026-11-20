// ICaptureService.aidl
package com.syameimarukoa.pscam_recorder;

interface ICaptureService {
    int nativeVersionCode();
    int uploadFirmware(String path);
    long dumpFrames(String path, int mode, int frameCount);
}
