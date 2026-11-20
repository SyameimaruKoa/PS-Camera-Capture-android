#include <jni.h>

extern "C" JNIEXPORT jstring JNICALL
Java_com_syameimarukoa_pscam_1recorder_NativeBridge_nativeVersion(JNIEnv* env, jobject) {
    return env->NewStringUTF("0.1.0");
}
