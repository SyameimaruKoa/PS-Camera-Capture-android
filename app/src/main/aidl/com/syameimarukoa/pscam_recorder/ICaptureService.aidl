// ICaptureService.aidl
package com.syameimarukoa.pscam_recorder;

import android.view.Surface;

interface ICaptureService {
    int uploadFirmware(String path);
    int connectCamera(int mode);
    void disconnectCamera();
    int startRecording(String path);
    void stopRecording();
    String getStatus();
    String getLoad();
    void setPreviewSurface(in Surface surface);
    void setPreviewMode(int mode, boolean highRate);
    String getImaging();
    int setImaging(int wbAuto, int wbTemp, int powerLine, int videoGain, int micAuto, int micGain);
}
