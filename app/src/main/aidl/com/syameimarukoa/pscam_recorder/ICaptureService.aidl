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
    String getControls();
    int setControl(int id, int value);
}
