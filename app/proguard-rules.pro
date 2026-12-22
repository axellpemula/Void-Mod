# Release hardening (Fase 4): obfuscate + shrink so no license material and
# no mod class names survive as readable strings in classes.dex.
-keepattributes Signature,*Annotation*
-repackageclasses 'o'
-allowaccessmodification

# JNI: exported Java_* symbols must resolve; RegisterNatives targets keep the
# native method names that the JNINativeMethod table in LicenseNative.cpp
# refers to (nativeLicenseConfig on the kept ImGuiGLSurfaceView class).
-keepclasseswithmembernames class * { native <methods>; }

# Ed25519 signature verification for the license payload.
-keep class net.i2p.crypto.eddsa.** { *; }

# The merged game APK starts the overlay with a hardcoded smali call:
#   invoke-static {p0}, Lcom/aide/imgui/MainActivity;->Start(Landroid/content/Context;)V
# Class name, method name and descriptor must survive R8.
-keep class com.aide.imgui.MainActivity {
    public static void Start(android.content.Context);
}
