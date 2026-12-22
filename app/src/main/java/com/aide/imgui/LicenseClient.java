package com.aide.imgui;

import android.content.Context;
import android.content.SharedPreferences;
import android.os.SystemClock;
import android.provider.Settings;
import android.util.Base64;
import android.util.Log;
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

/**
 * Signed online license session. Endpoint material is resolved through the
 * native getter only (dex gate). The last accepted key is kept in private
 * app prefs so a relaunch auto-logins; transient network failures never end
 * an active session (only a server rejection or expiry does).
 */
final class LicenseClient {
    // Resolved at runtime from LicenseNative.cpp (OBFUSCATE) through the
    // registered native getter. No endpoint, slug, version or key literal
    // exists in this file - R8 may rename this class freely (CI gate: no
    // "LicenseClient", endpoint host, /api/validate, MCow prefix or slug
    // string may appear in classes.dex).
    private static final String ENDPOINT = ImGuiGLSurfaceView.nativeLicenseConfig(0);
    private static final String SLUG = ImGuiGLSurfaceView.nativeLicenseConfig(1);
    private static final String VERSION = ImGuiGLSurfaceView.nativeLicenseConfig(2);
    private static final String PUBLIC_DER = ImGuiGLSurfaceView.nativeLicenseConfig(3);
    private static final long REFRESH_MS = 5 * 60 * 1000L;
    // Retry cadence after a transient failure (offline, 5xx, rate limit).
    private static final long RETRY_MS = 30 * 1000L;
    private static final String PREFS_NAME = "mod_cfg";
    private static final String PREF_KEY = "saved_key";
    // Logcat tag shared with the IME retry diagnostics; never log key material.
    private static final String TAG = "VoidMod";
    private static final ScheduledExecutorService TIMER = Executors.newSingleThreadScheduledExecutor();
    private static final java.util.concurrent.ExecutorService WORKER = Executors.newSingleThreadExecutor();
    private static Context app;
    private static String key;
    private static String pendingLogin; // tap queued while a request is in flight
    private static boolean authorized, inFlight;
    private static long generation, deadline = Long.MAX_VALUE, refreshAt, retryAt;

    static synchronized void initialize(Context context) {
        if (app != null) return;
        app = context;
        TIMER.scheduleAtFixedRate(LicenseClient::tick, 1, 1, TimeUnit.SECONDS);
        // Auto-login: reuse the last accepted key so a relaunch needs no input.
        String saved = prefs().getString(PREF_KEY, null);
        if (saved != null && saved.matches("[A-Z0-9-]{6,128}")) {
            key = saved;
            authorized = false;
            generation++;
            Log.i(TAG, "auto-login: stored key found, validating");
            startRequest(generation, saved, false);
        }
    }

    static synchronized void login(String input) {
        if (app == null) return;
        String clean = input == null ? "" : input.trim().toUpperCase(Locale.ROOT);
        if (!clean.matches("[A-Z0-9-]{6,128}")) {
            WORKER.execute(() -> ImGuiGLSurfaceView.licenseState(false, "Format key tidak valid", 0, 0));
            return;
        }
        if (inFlight) {
            // Never drop a login tap: cancel the in-flight request (stale
            // answers are ignored via generation) and submit right after it.
            generation++;
            pendingLogin = clean;
            Log.i(TAG, "login queued behind in-flight request");
            return;
        }
        key = clean;
        authorized = false;
        retryAt = 0;
        generation++;
        startRequest(generation, clean, true);
    }

    private static synchronized void startRequest(long token, String value, boolean userTyped) {
        if (inFlight) return;
        inFlight = true;
        WORKER.execute(() -> validate(token, value, userTyped));
    }

    private static synchronized void tick() {
        long now = SystemClock.elapsedRealtime();
        if (!authorized) {
            // Unresolved key (first login, auto-login, or transient failure):
            // keep retrying so a temporary outage never traps the user on the
            // login screen with a valid key.
            if (key != null && retryAt > 0 && now >= retryAt && !inFlight) {
                startRequest(generation, key, false);
            }
            return;
        }
        if (now >= deadline) {
            authorized = false; key = null; generation++; retryAt = 0;
            clearSavedKey();
            ImGuiGLSurfaceView.licenseState(false, "Key kedaluwarsa", 0, 0);
        } else if (now >= refreshAt && !inFlight && key != null) {
            startRequest(generation, key, false);
        }
    }

    private static SharedPreferences prefs() {
        return app.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE);
    }

    // commit() (not apply()): the key must be on disk before the UI reports
    // success - an async write can be lost if the game process is killed
    // right after login.
    private static void saveKey(String value) {
        try {
            if (prefs().edit().putString(PREF_KEY, value).commit()) {
                Log.i(TAG, "license key saved");
            } else {
                Log.w(TAG, "license key save failed (disk write)");
            }
        } catch (RuntimeException e) {
            // Persistence is best effort; the in-memory session still works.
            Log.w(TAG, "license key save error: " + e.getMessage());
        }
    }

    private static void clearSavedKey() {
        try {
            prefs().edit().remove(PREF_KEY).commit();
            Log.i(TAG, "license key cleared");
        } catch (RuntimeException ignored) {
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

    private static void validate(long token, String value, boolean userTyped) {
        HttpsURLConnection conn = null;
        final long started = SystemClock.elapsedRealtime();
        // Set once the server answered with a parseable body: only then is a
        // rejection definitive. Everything before (timeouts, refused
        // connections, 5xx/429 bodies) is transient and must not drop an
        // authorized session - that used to reset every feature flag on a
        // 5-minute refresh blip.
        int statusCode = -1;
        boolean responseParsed = false;
        try {
            byte[] random = new byte[24]; new SecureRandom().nextBytes(random);
            String nonce = Base64.encodeToString(random, Base64.URL_SAFE | Base64.NO_PADDING | Base64.NO_WRAP);
            String hwid = hardwareId(app);
            JSONObject request = new JSONObject().put("key", value).put("tool_slug", SLUG)
                    .put("tool_version", VERSION).put("hardware_id", hwid).put("nonce", nonce);
            conn = (HttpsURLConnection) new URL(ENDPOINT).openConnection();
            conn.setConnectTimeout(10000); conn.setReadTimeout(10000);
            conn.setInstanceFollowRedirects(false);
            conn.setRequestMethod("POST");
            conn.setDoOutput(true);
            conn.setRequestProperty("Content-Type", "application/json");
            byte[] requestBytes = request.toString().getBytes(StandardCharsets.UTF_8);
            conn.setFixedLengthStreamingMode(requestBytes.length);
            try (OutputStream out = conn.getOutputStream()) { out.write(requestBytes); }
            int status = conn.getResponseCode();
            statusCode = status;
            InputStream stream = status >= 200 && status < 300 ? conn.getInputStream() : conn.getErrorStream();
            if (stream == null) throw new Exception("server_error");
            JSONObject response = new JSONObject(new String(readBounded(stream), StandardCharsets.UTF_8));
            responseParsed = true;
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
                retryAt = 0;
                authorized = true;
                saveKey(value);
                Log.i(TAG, "license ok, session active");
                ImGuiGLSurfaceView.licenseState(true, "OK", expires, remaining);
            }
        } catch (Exception ex) {
            synchronized (LicenseClient.class) {
                if (token != generation) return;
                String reason = ex.getMessage();
                if (reason == null || !reason.matches("[a-z_]{1,48}")) reason = "network_error";
                long now = SystemClock.elapsedRealtime();
                boolean definitive = responseParsed && statusCode >= 0 &&
                        statusCode < 500 && statusCode != 429;
                if (definitive) {
                    // The server actively rejected the key: drop the session.
                    // The stored copy is forgotten only for an explicit expiry
                    // or when the user just typed this key - an auto-login hit
                    // by an infra-style rejection must keep the saved key so
                    // auto-login survives the next launch.
                    Log.w(TAG, "license rejected: " + reason + (userTyped ? " (manual)" : " (auto)"));
                    authorized = false; key = null; retryAt = 0;
                    boolean forget = userTyped || "key_expired".equals(reason);
                    if (forget) {
                        String saved = null;
                        try { saved = prefs().getString(PREF_KEY, null); } catch (RuntimeException ignored) {}
                        if (saved != null && saved.equals(value)) clearSavedKey();
                    }
                    ImGuiGLSurfaceView.licenseState(false, reason, 0, 0);
                } else {
                    // Transient: keep the active session and the stored key.
                    Log.i(TAG, "license transient: " + reason + ", retry in 30s");
                    if (authorized) {
                        refreshAt = now + RETRY_MS;
                    } else {
                        retryAt = now + RETRY_MS;
                        ImGuiGLSurfaceView.licenseState(false, reason, 0, 0);
                    }
                }
            }
        } finally {
            if (conn != null) conn.disconnect();
            synchronized (LicenseClient.class) {
                inFlight = false;
                if (pendingLogin != null) {
                    // A tap arrived while the previous request ran: the
                    // generation bump above already invalidated it, so this
                    // key now becomes the active request.
                    String queued = pendingLogin;
                    pendingLogin = null;
                    key = queued;
                    authorized = false;
                    retryAt = 0;
                    generation++;
                    Log.i(TAG, "login queue flushed");
                    startRequest(generation, queued, true);
                }
            }
        }
    }
}
