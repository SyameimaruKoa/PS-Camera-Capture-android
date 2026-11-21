// ICaptureService.aidl
package com.syameimarukoa.pscam_recorder;

import android.view.Surface;

interface ICaptureService {
    int nativeVersionCode();
    int uploadFirmware(String path);
    long dumpFrames(String path, int mode, int frameCount);
    void setPreviewSurface(in Surface surface);
    String getControls();
    int setControl(int id, int value);
}
