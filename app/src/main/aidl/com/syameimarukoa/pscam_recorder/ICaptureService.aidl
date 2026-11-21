// ICaptureService.aidl
package com.syameimarukoa.pscam_recorder;

import android.view.Surface;

interface ICaptureService {
    int nativeVersionCode();
    int uploadFirmware(String path);
    int connectCamera(int mode);
    void disconnectCamera();
    int startRecording(String path);
    void stopRecording();
    String getStatus();
    String getLoad();
    void setPreviewSurface(in Surface surface);
    void setPreviewMode(int mode, boolean highRate);
    String getControls();
    int setControl(int id, int value);
}
