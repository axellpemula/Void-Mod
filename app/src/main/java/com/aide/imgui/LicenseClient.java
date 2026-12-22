package com.aide.imgui;

import android.content.Context;
import android.os.SystemClock;
import android.provider.Settings;
import android.util.Base64;
import net.i2p.crypto.eddsa.EdDSAEngine;
import net.i2p.crypto.eddsa.EdDSAPublicKey;
import java.security.spec.X509EncodedKeySpec;
import org.json.JSONObject;
import java.io.ByteArrayOutputStream;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.URL;
import java.nio.charset.StandardCharsets;
import java.security.MessageDigest;
import java.security.SecureRandom;
import java.util.Locale;
import java.util.concurrent.Executors;
import java.util.concurrent.ScheduledExecutorService;
import java.util.concurrent.TimeUnit;
import javax.net.ssl.HttpsURLConnection;

/** Signed online license session. Keys are held in process memory only. */
final class LicenseClient {
    // Resolved at runtime from LicenseNative.cpp (AY_OBFUSCATE) through the
    // registered native getter. No endpoint, slug, version or key literal
    // exists in this file - R8 may rename this class freely (CI gate: no
    // "LicenseClient", endpoint host, /api/validate, MCow prefix or slug
    // string may appear in classes.dex).
    private static final String ENDPOINT = ImGuiGLSurfaceView.nativeLicenseConfig(0);
    private static final String SLUG = ImGuiGLSurfaceView.nativeLicenseConfig(1);
    private static final String VERSION = ImGuiGLSurfaceView.nativeLicenseConfig(2);
    private static final String PUBLIC_DER = ImGuiGLSurfaceView.nativeLicenseConfig(3);
    private static final long REFRESH_MS = 5 * 60 * 1000L;
    private static final ScheduledExecutorService TIMER = Executors.newSingleThreadScheduledExecutor();
    private static final java.util.concurrent.ExecutorService WORKER = Executors.newSingleThreadExecutor();
    private static Context app;
    private static String key;
    private static boolean authorized, inFlight;
    private static long generation, deadline = Long.MAX_VALUE, refreshAt;

    static synchronized void initialize(Context context) {
        if (app != null) return;
        app = context;
        TIMER.scheduleAtFixedRate(LicenseClient::tick, 1, 1, TimeUnit.SECONDS);
    }

    static synchronized void login(String input) {
        if (app == null || inFlight) return;
        String clean = input == null ? "" : input.trim().toUpperCase(Locale.ROOT);
        if (!clean.matches("[A-Z0-9-]{6,128}")) {
            WORKER.execute(() -> ImGuiGLSurfaceView.licenseState(false, "Format key tidak valid", 0, 0));
            return;
        }
        key = clean;
        authorized = false;
        generation++;
        startRequest(generation, clean);
    }

    private static synchronized void startRequest(long token, String value) {
        if (inFlight) return;
        inFlight = true;
        WORKER.execute(() -> validate(token, value));
    }

    private static synchronized void tick() {
        if (!authorized) return;
        long now = SystemClock.elapsedRealtime();
        if (now >= deadline) {
            authorized = false; key = null; generation++;
            ImGuiGLSurfaceView.licenseState(false, "Key kedaluwarsa", 0, 0);
        } else if (now >= refreshAt && !inFlight && key != null) {
            startRequest(generation, key);
        }
    }

    private static String hardwareId(Context context) throws Exception {
        String id = Settings.Secure.getString(context.getContentResolver(), Settings.Secure.ANDROID_ID);
        if (id == null || id.isEmpty()) throw new Exception("device_id_unavailable");
        byte[] hash = MessageDigest.getInstance("SHA-256").digest((SLUG + "|" + id).getBytes(StandardCharsets.UTF_8));
        StringBuilder out = new StringBuilder();
        for (byte b : hash) out.append(String.format(Locale.ROOT, "%02x", b & 255));
        return out.toString();
    }

    private static byte[] readBounded(InputStream input) throws Exception {
        try (InputStream in = input; ByteArrayOutputStream out = new ByteArrayOutputStream()) {
            byte[] buffer = new byte[2048]; int n;
            while ((n = in.read(buffer)) != -1) {
                if (out.size() + n > 16384) throw new Exception("response_too_large");
                out.write(buffer, 0, n);
            }
            return out.toByteArray();
        }
    }

    private static void validate(long token, String value) {
        HttpsURLConnection conn = null;
        final long started = SystemClock.elapsedRealtime();
        try {
            byte[] random = new byte[24]; new SecureRandom().nextBytes(random);
            String nonce = Base64.encodeToString(random, Base64.URL_SAFE | Base64.NO_PADDING | Base64.NO_WRAP);
            String hwid = hardwareId(app);
            JSONObject request = new JSONObject().put("key", value).put("tool_slug", SLUG)
                    .put("tool_version", VERSION).put("hardware_id", hwid).put("nonce", nonce);
            conn = (HttpsURLConnection) new URL(ENDPOINT).openConnection();
            conn.setConnectTimeout(10000); conn.setReadTimeout(10000);
            conn.setInstanceFollowRedirects(false); conn.setRequestMethod("POST"); conn.setDoOutput(true);
            conn.setRequestProperty("Content-Type", "application/json");
            byte[] requestBytes = request.toString().getBytes(StandardCharsets.UTF_8);
            conn.setFixedLengthStreamingMode(requestBytes.length);
            try (OutputStream out = conn.getOutputStream()) { out.write(requestBytes); }
            int status = conn.getResponseCode();
            InputStream stream = status >= 200 && status < 300 ? conn.getInputStream() : conn.getErrorStream();
            if (stream == null) throw new Exception("server_error");
            JSONObject response = new JSONObject(new String(readBounded(stream), StandardCharsets.UTF_8));
            if (!response.has("payload") || !response.has("signature")) {
                String reason = response.optString("reason", "validation_failed");
                if (!reason.matches("[a-z_]{1,48}")) reason = "validation_failed";
                throw new Exception(reason);
            }
            if (status < 200 || status >= 300) throw new Exception("server_error");
            byte[] payload = Base64.decode(response.getString("payload"), Base64.DEFAULT);
            byte[] signature = Base64.decode(response.getString("signature"), Base64.DEFAULT);
            EdDSAEngine verifier = new EdDSAEngine(MessageDigest.getInstance("SHA-512"));
            verifier.initVerify(new EdDSAPublicKey(new X509EncodedKeySpec(Base64.decode(PUBLIC_DER, Base64.DEFAULT))));
            verifier.update(payload);
            if (!verifier.verify(signature)) throw new Exception("bad_signature");
            JSONObject p = new JSONObject(new String(payload, StandardCharsets.UTF_8));
            if (!p.optBoolean("valid", false) || !nonce.equals(p.optString("nonce")) ||
                !hwid.equals(p.optString("hardware_id")) || !SLUG.equals(p.optString("tool")) ||
                !VERSION.equals(p.optString("version"))) throw new Exception("payload_mismatch");
            long server = LicenseTime.parse(p.getString("server_time"));
            if (!p.has("expired_at")) throw new Exception("payload_mismatch");
            boolean permanent = p.isNull("expired_at");
            long expires = permanent ? 0 : LicenseTime.parse(p.getString("expired_at"));
            long remaining = permanent ? Long.MAX_VALUE : expires - server - (SystemClock.elapsedRealtime() - started);
            if (remaining <= 0) throw new Exception("key_expired");
            synchronized (LicenseClient.class) {
                if (token != generation) return;
                long now = SystemClock.elapsedRealtime();
                deadline = remaining == Long.MAX_VALUE || remaining > Long.MAX_VALUE - now ? Long.MAX_VALUE : now + remaining;
                refreshAt = now + REFRESH_MS;
                authorized = true;
                ImGuiGLSurfaceView.licenseState(true, "OK", expires, remaining);
            }
        } catch (Exception ex) {
            synchronized (LicenseClient.class) {
                if (token != generation) return;
                authorized = false; key = null;
                String reason = ex.getMessage();
                if (reason == null || !reason.matches("[a-z_]{1,48}")) reason = "network_error";
                ImGuiGLSurfaceView.licenseState(false, reason, 0, 0);
            }
        } finally {
            if (conn != null) conn.disconnect();
            synchronized (LicenseClient.class) { inFlight = false; }
        }
    }
}
