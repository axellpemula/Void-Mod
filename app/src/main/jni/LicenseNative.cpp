// LicenseNative.cpp - every license material lives here behind AY_OBFUSCATE.
// LicenseClient.java reads these values through the registered native getter,
// so the endpoint, slug, tool version and public key can never appear as a
// string inside classes.dex (CI gate scans the dex for exactly those values).
#include <jni.h>

#include "Includes/obfuscate.h"

namespace {

// Config indices handed to ImGuiGLSurfaceView.nativeLicenseConfig(int):
// 0 = validation endpoint, 1 = tool slug, 2 = tool version, 3 = Ed25519 public key.
jstring GetLicenseConfig(JNIEnv* env, jclass, jint which) {
    const char* value = nullptr;
    switch (which) {
        case 0:
            value = AY_OBFUSCATE("https://xlooppanelid.vercel.app/api/validate");
            break;
        case 1:
            value = AY_OBFUSCATE("tankstars");
            break;
        case 2:
            value = AY_OBFUSCATE("0.2.0");
            break;
        case 3:
            // PLACEHOLDER: replace with the real panel public key before
            // production use (user-provided placeholder for this build).
            value = AY_OBFUSCATE("MCowBQYDK2VwAyEAKgIC1sJK8ls/kT0dYZTpJkHb6Imjp0knnY/mn6FkOb4=");
            break;
        default:
            break;
    }
    if (!value) return env->NewStringUTF("");
    return env->NewStringUTF(value);
}

const JNINativeMethod kLicenseMethods[] = {
    {"nativeLicenseConfig", "(I)Ljava/lang/String;", reinterpret_cast<void*>(GetLicenseConfig)},
};

}  // namespace

// Called from JNI_OnLoad in native_imgui.cpp. RegisterNatives (instead of an
// exported Java_* symbol) keeps the call site decoupled from the Java class
// name: ImGuiGLSurfaceView is kept by the native-methods keep rule, while
// LicenseClient itself carries no native method and can be renamed by R8.
int RegisterLicenseNatives(JNIEnv* env) {
    if (!env) return -1;
    jclass viewClass = env->FindClass("com/aide/imgui/ImGuiGLSurfaceView");
    if (!viewClass) {
        env->ExceptionClear();
        return -1;
    }
    int rc = env->RegisterNatives(viewClass, kLicenseMethods,
                                  sizeof(kLicenseMethods) / sizeof(kLicenseMethods[0]));
    env->DeleteLocalRef(viewClass);
    return rc;
}
