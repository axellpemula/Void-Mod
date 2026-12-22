package com.aide.imgui;

import android.app.Activity;
import android.app.Dialog;
import android.content.Context;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.ColorFilter;
import android.graphics.Paint;
import android.graphics.Path;
import android.graphics.PixelFormat;
import android.graphics.Rect;
import android.graphics.Typeface;
import android.graphics.drawable.ColorDrawable;
import android.graphics.drawable.Drawable;
import android.graphics.drawable.GradientDrawable;
import android.opengl.GLSurfaceView;
import android.os.Build;
import android.os.Looper;
import android.util.Log;
import android.text.Editable;
import android.text.InputFilter;
import android.text.InputType;
import android.text.TextWatcher;
import android.text.method.PasswordTransformationMethod;
import android.util.TypedValue;
import android.view.ContextThemeWrapper;
import android.view.Gravity;
import android.view.KeyCharacterMap;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.View;
import android.view.ViewGroup;
import android.view.ViewTreeObserver;
import android.view.Window;
import android.view.WindowInsets;
import android.view.WindowManager;
import android.view.inputmethod.BaseInputConnection;
import android.view.inputmethod.EditorInfo;
import android.view.inputmethod.InputConnection;
import android.view.inputmethod.InputMethodManager;
import android.widget.EditText;
import android.widget.FrameLayout;
import android.widget.ImageView;
import android.widget.LinearLayout;
import android.widget.TextView;

import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicLong;

import javax.microedition.khronos.egl.EGLConfig;
import javax.microedition.khronos.opengles.GL10;

public class ImGuiGLSurfaceView extends GLSurfaceView {

    static {
        System.loadLibrary("native_imgui");
    }

    private static final int INPUT_FLAG_MULTILINE = 1;
    private static final int INPUT_FLAG_PASSWORD = 1 << 1;
    private static final int INPUT_FLAG_UPPERCASE = 1 << 2;

    private static final int META_SHIFT = 1;
    private static final int META_CTRL = 1 << 1;
    private static final int META_ALT = 1 << 2;

    private static final AtomicLong NEXT_VIEW_ID = new AtomicLong(1L);

    private final long viewId;
    private final float density;
    private final String iniFilePath;
    private final boolean overlayMode;
    private final boolean transparentSurface;
    // Drive text input through a small EditText dialog instead of relying on
    // showSoftInput() on the GLSurfaceView, so input works consistently in
    // both standalone and overlay modes.
    private final boolean dialogTextInput;
    private volatile boolean lastWantTextInput = false;
    private volatile Thread glThread;
    private int activePointerId = MotionEvent.INVALID_POINTER_ID;
    private Dialog inputDialog;
    private SyncedEditText activeEdit;
    private long latestEditSeq = 0L;
    private long lastNotifiedAckSeq = 0L;
    private boolean suppressTextWatcher = false;
    private boolean inTextChange = false;

    public ImGuiGLSurfaceView(Context context) {
        this(context, false, true, false);
    }

    public ImGuiGLSurfaceView(Context context, boolean overlayMode) {
        this(context, overlayMode, true, overlayMode);
    }

    public ImGuiGLSurfaceView(Context context, boolean overlayMode, boolean dialogTextInput) {
        this(context, overlayMode, dialogTextInput, overlayMode);
    }

    public ImGuiGLSurfaceView(
            Context context, boolean overlayMode, boolean dialogTextInput, boolean transparentSurface) {
        super(context);
        LicenseClient.initialize(context.getApplicationContext());

        this.viewId = NEXT_VIEW_ID.getAndIncrement();
        this.density = context.getResources().getDisplayMetrics().density;
        this.iniFilePath = context.getFilesDir().getAbsolutePath() + "/imgui.ini";
        this.overlayMode = overlayMode;
        this.dialogTextInput = dialogTextInput;
        this.transparentSurface = overlayMode || transparentSurface;

        setEGLContextClientVersion(3);
        setEGLConfigChooser(8, 8, 8, 8, 16, 0);
        setPreserveEGLContextOnPause(true);

        if (this.transparentSurface) {
            setZOrderOnTop(true);
            getHolder().setFormat(PixelFormat.TRANSLUCENT);
        }
        if (overlayMode) {
            setFocusable(false);
            setFocusableInTouchMode(false);
        } else {
            setFocusable(true);
            setFocusableInTouchMode(true);
        }

        setRenderer(new ImGuiRenderer(this));
        setRenderMode(GLSurfaceView.RENDERMODE_CONTINUOUSLY);
    }

    public void shutdown() {
        activePointerId = MotionEvent.INVALID_POINTER_ID;
        if (Looper.myLooper() == Looper.getMainLooper()) {
            dismissInputDialog();
        } else {
            post(new Runnable() {
                @Override
                public void run() {
                    dismissInputDialog();
                }
            });
        }

        Thread thread = glThread;
        if (thread == null) {
            return;
        }
        if (Thread.currentThread() == thread) {
            nativeShutdown(viewId);
            glThread = null;
            return;
        }

        CountDownLatch latch = new CountDownLatch(1);
        queueEvent(new ShutdownTask(this, latch));
        try {
            latch.await(150L, TimeUnit.MILLISECONDS);
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
        }
    }

    @Override
    protected void onDetachedFromWindow() {
        dismissInputDialog();
        super.onDetachedFromWindow();
    }

    @Override
    public boolean onCheckIsTextEditor() {
        if (dialogTextInput) {
            return false;
        }
        return !overlayMode || lastWantTextInput;
    }

    @Override
    public InputConnection onCreateInputConnection(EditorInfo outAttrs) {
        outAttrs.inputType = InputType.TYPE_NULL;
        outAttrs.imeOptions = EditorInfo.IME_FLAG_NO_EXTRACT_UI | EditorInfo.IME_ACTION_DONE;
        return new ImGuiInputConnection(this);
    }

    @Override
    public boolean onTouchEvent(MotionEvent event) {
        int action = event.getActionMasked();
        int pointerIndex = event.getActionIndex();

        if (activePointerId == MotionEvent.INVALID_POINTER_ID) {
            if (action != MotionEvent.ACTION_DOWN && action != MotionEvent.ACTION_POINTER_DOWN) {
                return false;
            }
            float x = event.getX(pointerIndex);
            float y = event.getY(pointerIndex);
            int toolType = event.getToolType(pointerIndex);
            if (transparentSurface && !nativeIsPointOnMenu(x, y)) {
                return false;
            }
            activePointerId = event.getPointerId(pointerIndex);
            if (!overlayMode && action == MotionEvent.ACTION_DOWN) {
                requestFocus();
            }
            queueEvent(new TouchTask(viewId, MotionEvent.ACTION_DOWN, x, y, toolType));
            return true;
        }

        int trackedIndex = event.findPointerIndex(activePointerId);
        if (action == MotionEvent.ACTION_CANCEL || trackedIndex < 0) {
            float x = (trackedIndex >= 0) ? event.getX(trackedIndex) : 0.0f;
            float y = (trackedIndex >= 0) ? event.getY(trackedIndex) : 0.0f;
            int toolType = (trackedIndex >= 0) ? event.getToolType(trackedIndex) : MotionEvent.TOOL_TYPE_FINGER;
            activePointerId = MotionEvent.INVALID_POINTER_ID;
            queueEvent(new TouchTask(viewId, MotionEvent.ACTION_CANCEL, x, y, toolType));
            return true;
        }

        if (action == MotionEvent.ACTION_MOVE) {
            queueEvent(new TouchTask(
                    viewId,
                    MotionEvent.ACTION_MOVE,
                    event.getX(trackedIndex),
                    event.getY(trackedIndex),
                    event.getToolType(trackedIndex)));
            return true;
        }

        if (action == MotionEvent.ACTION_UP
                || (action == MotionEvent.ACTION_POINTER_UP
                && event.getPointerId(pointerIndex) == activePointerId)) {
            activePointerId = MotionEvent.INVALID_POINTER_ID;
            queueEvent(new TouchTask(
                    viewId,
                    MotionEvent.ACTION_UP,
                    event.getX(trackedIndex),
                    event.getY(trackedIndex),
                    event.getToolType(trackedIndex)));
            return true;
        }

        return true;
    }

    @Override
    public boolean onGenericMotionEvent(MotionEvent event) {
        float x = event.getX();
        float y = event.getY();
        if (transparentSurface && !nativeIsPointOnMenu(x, y)) {
            return false;
        }

        queueEvent(new GenericMotionTask(
                viewId,
                event.getActionMasked(),
                x,
                y,
                event.getAxisValue(MotionEvent.AXIS_HSCROLL),
                event.getAxisValue(MotionEvent.AXIS_VSCROLL),
                event.getButtonState(),
                event.getToolType(0)));
        return true;
    }

    @Override
    public boolean onKeyDown(int keyCode, KeyEvent event) {
        if (isSystemKey(keyCode)) {
            return super.onKeyDown(keyCode, event);
        }

        int rawUnicode = event.getUnicodeChar();
        int unicodeChar = (rawUnicode != 0 && (rawUnicode & KeyCharacterMap.COMBINING_ACCENT) == 0)
                ? rawUnicode
                : 0;
        queueEvent(new KeyTask(viewId, keyCode, true, unicodeChar, getMetaFlags(event)));
        return true;
    }

    @Override
    public boolean onKeyUp(int keyCode, KeyEvent event) {
        if (isSystemKey(keyCode)) {
            return super.onKeyUp(keyCode, event);
        }

        queueEvent(new KeyTask(viewId, keyCode, false, 0, getMetaFlags(event)));
        return true;
    }

    private static int getMetaFlags(KeyEvent event) {
        int flags = 0;
        if (event.isShiftPressed()) {
            flags |= META_SHIFT;
        }
        if (event.isCtrlPressed()) {
            flags |= META_CTRL;
        }
        if (event.isAltPressed()) {
            flags |= META_ALT;
        }
        return flags;
    }

    private static boolean isSystemKey(int keyCode) {
        return keyCode == KeyEvent.KEYCODE_BACK
                || keyCode == KeyEvent.KEYCODE_VOLUME_UP
                || keyCode == KeyEvent.KEYCODE_VOLUME_DOWN
                || keyCode == KeyEvent.KEYCODE_VOLUME_MUTE
                || keyCode == KeyEvent.KEYCODE_POWER
                || keyCode == KeyEvent.KEYCODE_HOME;
    }

    private void onFrameRendered(boolean wantTextInput) {
        if (wantTextInput != lastWantTextInput) {
            lastWantTextInput = wantTextInput;
            lastNotifiedAckSeq = 0L;
            if (dialogTextInput) {
                final boolean show = wantTextInput;
                post(new Runnable() {
                    @Override
                    public void run() {
                        if (show) {
                            if (!showInputDialog() && inputDialog == null) {
                                Log.w("VoidMod", "input dialog failed to open, retrying next frame");
                                lastWantTextInput = false;
                            }
                        } else {
                            dismissInputDialog();
                        }
                    }
                });
            } else {
                post(new KeyboardVisibilityTask(this, wantTextInput));
            }
        } else if (wantTextInput && dialogTextInput) {
            long ackSeq = nativeGetAckInputSeq();
            if (ackSeq != lastNotifiedAckSeq) {
                lastNotifiedAckSeq = ackSeq;
                final long targetSeq = ackSeq;
                post(new Runnable() {
                    @Override
                    public void run() {
                        syncInputDialogText(targetSeq);
                    }
                });
            }
        }
    }

    private int dp(float value) {
        return (int) (value * density + 0.5f);
    }

    /**
     * Shows the slim text bar (EditText + check button) right above the
     * keyboard, pre-filled with the text of the focused ImGui field.
     */
    private boolean showInputDialog() {
        if (inputDialog != null) {
            return true;
        }
        if (!isAttachedToWindow()) {
            Log.w("VoidMod", "input dialog: view not attached yet, will retry");
            return false;
        }
        final Activity activity = MainActivity.unwrapActivity(getContext());
        if (activity == null || activity.isFinishing() || activity.isDestroyed()) {
            Log.w("VoidMod", "input dialog: no live activity (activity=" + activity + ")");
            return false;
        }

        int dialogTheme = (Build.VERSION.SDK_INT >= 30)
                ? android.R.style.Theme_Translucent_NoTitleBar_Fullscreen
                : android.R.style.Theme_Translucent_NoTitleBar;
        final Dialog dialog = new Dialog(activity, dialogTheme);
        dialog.requestWindowFeature(Window.FEATURE_NO_TITLE);

        Context uiContext = new ContextThemeWrapper(activity, android.R.style.Theme_Material_Light);

        final FrameLayout content = new FrameLayout(uiContext);
        content.setBackgroundColor(Color.TRANSPARENT);

        final LinearLayout barContainer = new LinearLayout(uiContext);
        barContainer.setOrientation(LinearLayout.VERTICAL);
        FrameLayout.LayoutParams barParams = new FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        barParams.gravity = Gravity.BOTTOM;
        content.addView(barContainer, barParams);

        View topBorder = new View(uiContext);
        topBorder.setBackgroundColor(0xFFC0C0C0);
        barContainer.addView(topBorder, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, Math.max(1, dp(0.75f))));

        final LinearLayout row = new LinearLayout(uiContext);
        row.setOrientation(LinearLayout.HORIZONTAL);
        row.setGravity(Gravity.CENTER_VERTICAL);
        final int basePadLeft = dp(6);
        final int basePadTop = dp(5);
        final int basePadRight = dp(2);
        final int basePadBottom = dp(5);
        row.setPadding(basePadLeft, basePadTop, basePadRight, basePadBottom);
        row.setBackgroundColor(0xFFE0E0E0);
        barContainer.addView(row, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));

        GradientDrawable editBg = new GradientDrawable();
        editBg.setColor(Color.WHITE);
        editBg.setCornerRadius(dp(5));
        editBg.setStroke(Math.max(1, dp(0.75f)), 0xFFC6C6C6);

        final int inputFlags = nativeGetInputFlags();
        final boolean isMultiline = (inputFlags & INPUT_FLAG_MULTILINE) != 0;
        final boolean isPassword = (inputFlags & INPUT_FLAG_PASSWORD) != 0;
        final boolean isUppercase = (inputFlags & INPUT_FLAG_UPPERCASE) != 0;

        final SyncedEditText edit = new SyncedEditText(uiContext);
        if (isMultiline) {
            edit.setSingleLine(false);
            edit.setMaxLines(4);
            int type = InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_FLAG_MULTI_LINE;
            type |= isUppercase
                    ? InputType.TYPE_TEXT_FLAG_CAP_CHARACTERS
                    : InputType.TYPE_TEXT_FLAG_CAP_SENTENCES;
            edit.setInputType(type);
        } else {
            edit.setSingleLine(true);
            if (isPassword) {
                edit.setInputType(InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_VARIATION_PASSWORD);
                edit.setTransformationMethod(PasswordTransformationMethod.getInstance());
            } else {
                int type = InputType.TYPE_CLASS_TEXT;
                if (isUppercase) {
                    type |= InputType.TYPE_TEXT_FLAG_CAP_CHARACTERS;
                }
                edit.setInputType(type);
            }
            edit.setImeOptions(EditorInfo.IME_ACTION_DONE);
        }
        if (isUppercase && !isPassword) {
            edit.setFilters(new InputFilter[] { new InputFilter.AllCaps() });
        }
        edit.setBackground(editBg);
        edit.setMinimumHeight(0);
        edit.setMinHeight(0);
        edit.setPadding(dp(10), dp(6), dp(10), dp(6));
        edit.setTextColor(0xFF111111);
        edit.setHintTextColor(0xFF808080);
        edit.setTextSize(TypedValue.COMPLEX_UNIT_SP, 18);
        if (!isPassword) {
            edit.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        }
        latestEditSeq = 0L;
        inTextChange = false;
        String initial = nativeGetInputText();
        edit.setText(initial != null ? initial : "");
        edit.setSelection(edit.getText().length());
        int initialUtf8Len = utf8ByteOffset(edit.getText(), edit.getText().length());
        nativeSetInputSelection(initialUtf8Len, initialUtf8Len);
        edit.addTextChangedListener(new TextWatcher() {
            private int pendingStart = 0;
            private int pendingDelLen = 0;
            private String pendingInsert = "";
            private boolean pendingValid = false;

            @Override
            public void beforeTextChanged(CharSequence s, int start, int count, int after) {
                if (suppressTextWatcher) {
                    pendingValid = false;
                    return;
                }
                inTextChange = true;
                pendingStart = utf8ByteOffset(s, start);
                pendingDelLen = utf8ByteOffset(s, start + count) - pendingStart;
                pendingValid = true;
            }

            @Override
            public void onTextChanged(CharSequence s, int start, int before, int count) {
                if (suppressTextWatcher || !pendingValid) {
                    return;
                }
                pendingInsert = (count > 0) ? s.subSequence(start, start + count).toString() : "";
            }

            @Override
            public void afterTextChanged(Editable s) {
                inTextChange = false;
                if (suppressTextWatcher || !pendingValid) {
                    pendingValid = false;
                    return;
                }
                pendingValid = false;
                if (pendingDelLen == 0 && pendingInsert.isEmpty()) {
                    return;
                }
                long seq = ++latestEditSeq;
                nativeQueueTextEdit(seq, pendingStart, pendingDelLen, pendingInsert);
            }
        });
        edit.setOnSelectionChangedListener(new SyncedEditText.OnSelectionChangedListener() {
            @Override
            public void onSelectionChanged(int selStart, int selEnd) {
                if (suppressTextWatcher || inTextChange || selStart < 0 || selEnd < 0) {
                    return;
                }
                CharSequence text = edit.getText();
                int utf8Start = utf8ByteOffset(text, selStart);
                int utf8End = utf8ByteOffset(text, selEnd);
                nativeSetInputSelection(utf8Start, utf8End);
            }
        });
        LinearLayout.LayoutParams editParams = new LinearLayout.LayoutParams(
                0, ViewGroup.LayoutParams.WRAP_CONTENT, 1.0f);
        editParams.rightMargin = dp(4);
        row.addView(edit, editParams);

        ImageView confirm = new ImageView(uiContext);
        confirm.setScaleType(ImageView.ScaleType.FIT_CENTER);
        confirm.setImageDrawable(new CheckMarkDrawable(0xFF111111));
        confirm.setPadding(dp(10), dp(6), dp(10), dp(6));
        confirm.setContentDescription("Done");
        TypedValue rippleOut = new TypedValue();
        if (uiContext.getTheme().resolveAttribute(
                android.R.attr.selectableItemBackgroundBorderless, rippleOut, true)) {
            confirm.setBackgroundResource(rippleOut.resourceId);
        }
        row.addView(confirm, new LinearLayout.LayoutParams(dp(44), dp(36)));

        dialog.setContentView(content, new ViewGroup.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));
        dialog.setCanceledOnTouchOutside(false);
        dialog.setCancelable(true);

        final Runnable confirmAction = new Runnable() {
            @Override
            public void run() {
                dismissInputDialog();
                nativeCommitInputText();
            }
        };

        confirm.setOnClickListener(new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                confirmAction.run();
            }
        });
        edit.setOnEditorActionListener(new TextView.OnEditorActionListener() {
            @Override
            public boolean onEditorAction(TextView v, int actionId, KeyEvent event) {
                if (isMultiline && actionId != EditorInfo.IME_ACTION_DONE) {
                    return false;
                }
                confirmAction.run();
                return true;
            }
        });

        dialog.setOnCancelListener(new android.content.DialogInterface.OnCancelListener() {
            @Override
            public void onCancel(android.content.DialogInterface d) {
                nativeCancelInputText();
            }
        });
        dialog.setOnDismissListener(new android.content.DialogInterface.OnDismissListener() {
            @Override
            public void onDismiss(android.content.DialogInterface d) {
                if (inputDialog == d) {
                    inputDialog = null;
                    activeEdit = null;
                }
            }
        });

        Window window = dialog.getWindow();
        if (window != null) {
            window.setBackgroundDrawable(new ColorDrawable(Color.TRANSPARENT));
            window.setLayout(ViewGroup.LayoutParams.MATCH_PARENT,
                    ViewGroup.LayoutParams.MATCH_PARENT);
            window.setGravity(Gravity.BOTTOM);
            window.addFlags(WindowManager.LayoutParams.FLAG_DRAWS_SYSTEM_BAR_BACKGROUNDS);
            window.setStatusBarColor(Color.TRANSPARENT);
            window.setNavigationBarColor(Color.TRANSPARENT);
            // On API 30+, keep the window full-screen and lift the bar via IME
            // window insets so it sits flush above the keyboard. On older APIs,
            // ADJUST_RESIZE shrinks the translucent dialog above the IME.
            int adjustMode = (Build.VERSION.SDK_INT >= 30)
                    ? WindowManager.LayoutParams.SOFT_INPUT_ADJUST_NOTHING
                    : WindowManager.LayoutParams.SOFT_INPUT_ADJUST_RESIZE;
            window.setSoftInputMode(adjustMode
                    | WindowManager.LayoutParams.SOFT_INPUT_STATE_ALWAYS_VISIBLE);
            window.clearFlags(WindowManager.LayoutParams.FLAG_DIM_BEHIND);
            window.setDimAmount(0.0f);
            if (Build.VERSION.SDK_INT >= 28) {
                WindowManager.LayoutParams attrs = window.getAttributes();
                attrs.layoutInDisplayCutoutMode =
                        WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES;
                window.setAttributes(attrs);
            }
            if (Build.VERSION.SDK_INT >= 30) {
                window.setDecorFitsSystemWindows(false);
                window.getDecorView().setSystemUiVisibility(
                        View.SYSTEM_UI_FLAG_LAYOUT_STABLE
                                | View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION
                                | View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN
                                | View.SYSTEM_UI_FLAG_HIDE_NAVIGATION
                                | View.SYSTEM_UI_FLAG_FULLSCREEN
                                | View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY);
            }
        }

        content.setOnApplyWindowInsetsListener(new View.OnApplyWindowInsetsListener() {
            @Override
            public WindowInsets onApplyWindowInsets(View v, WindowInsets insets) {
                int ime = 0;
                int safeLeft = 0;
                int safeRight = 0;
                if (Build.VERSION.SDK_INT >= 30) {
                    ime = insets.getInsets(WindowInsets.Type.ime()).bottom;
                    if (ime <= 0) {
                        ime = insets.getInsets(WindowInsets.Type.navigationBars()).bottom;
                    }
                    safeLeft = insets.getInsets(
                            WindowInsets.Type.systemBars() | WindowInsets.Type.displayCutout()).left;
                    safeRight = insets.getInsets(
                            WindowInsets.Type.systemBars() | WindowInsets.Type.displayCutout()).right;
                }
                ViewGroup.LayoutParams lp = barContainer.getLayoutParams();
                if (lp instanceof FrameLayout.LayoutParams) {
                    FrameLayout.LayoutParams flp = (FrameLayout.LayoutParams) lp;
                    if (flp.bottomMargin != ime) {
                        flp.bottomMargin = ime;
                        barContainer.setLayoutParams(flp);
                    }
                }
                int padLeft = basePadLeft + safeLeft;
                int padRight = basePadRight + safeRight;
                if (row.getPaddingLeft() != padLeft || row.getPaddingRight() != padRight) {
                    row.setPadding(padLeft, basePadTop, padRight, basePadBottom);
                }
                return insets;
            }
        });

        activeEdit = edit;
        inputDialog = dialog;
        dialog.show();

        edit.requestFocus();
        // Soft keyboards attach lazily (and the game may steal window focus
        // right after the dialog opens): retry the IME show on a short backoff
        // and again whenever the dialog window regains focus.
        showImeWithRetry(edit, activity);
        final View decor = window != null ? window.getDecorView() : null;
        if (decor != null) {
            decor.getViewTreeObserver().addOnWindowFocusChangeListener(
                    new ViewTreeObserver.OnWindowFocusChangeListener() {
                        @Override
                        public void onWindowFocusChanged(boolean hasFocus) {
                            if (hasFocus && inputDialog != null && activeEdit != null) {
                                showImeWithRetry(activeEdit, activity);
                            }
                        }
                    });
        }
        return true;
    }

    /**
     * Shows the soft keyboard on the target view, retrying a few times
     * because showSoftInput() frequently returns false on the first call
     * after a dialog window appears. Failures are logged so a device that
     * still refuses the IME can be diagnosed from logcat.
     */
    private static void showImeWithRetry(final View target, final Activity activity) {
        final Runnable attempt = new Runnable() {
            int tries = 0;

            @Override
            public void run() {
                InputMethodManager imm = (InputMethodManager) activity
                        .getSystemService(Context.INPUT_METHOD_SERVICE);
                if (imm == null || target == null) {
                    return;
                }
                boolean shown = imm.showSoftInput(target, 0);
                if (!shown && tries < 5) {
                    tries++;
                    target.postDelayed(this, 250L * tries);
                } else if (!shown) {
                    Log.w("VoidMod", "IME refused to show after retries (editText focused="
                            + target.isFocused() + ")");
                }
            }
        };
        target.removeCallbacks(attempt);
        attempt.run();
    }

    private void syncInputDialogText(long targetSeq) {
        EditText edit = activeEdit;
        if (inputDialog == null || edit == null || targetSeq != latestEditSeq) {
            return;
        }
        String imguiText = nativeGetInputText();
        if (imguiText == null) {
            imguiText = "";
        }
        if (imguiText.equals(edit.getText().toString())) {
            return;
        }
        int cursorChar = utf8OffsetToCharIndex(imguiText, nativeGetInputCursor());
        suppressTextWatcher = true;
        edit.setText(imguiText);
        edit.setSelection(cursorChar);
        suppressTextWatcher = false;
        InputMethodManager imm = (InputMethodManager) edit.getContext()
                .getSystemService(Context.INPUT_METHOD_SERVICE);
        if (imm != null) {
            imm.restartInput(edit);
        }
    }

    private static int utf8ByteOffset(CharSequence text, int charIndex) {
        int limit = Math.max(0, Math.min(charIndex, text.length()));
        int bytes = 0;
        int i = 0;
        while (i < limit) {
            char c = text.charAt(i);
            if (c < 0x80) {
                bytes += 1;
                i += 1;
            } else if (c < 0x800) {
                bytes += 2;
                i += 1;
            } else if (Character.isHighSurrogate(c)
                    && i + 1 < limit
                    && Character.isLowSurrogate(text.charAt(i + 1))) {
                bytes += 4;
                i += 2;
            } else {
                bytes += 3;
                i += 1;
            }
        }
        return bytes;
    }

    private static int utf8OffsetToCharIndex(String text, int utf8Bytes) {
        if (utf8Bytes <= 0 || text.isEmpty()) {
            return 0;
        }
        int bytes = 0;
        int i = 0;
        final int len = text.length();
        while (i < len && bytes < utf8Bytes) {
            int cp = text.codePointAt(i);
            int cpBytes = (cp <= 0x7F) ? 1 : (cp <= 0x7FF) ? 2 : (cp <= 0xFFFF) ? 3 : 4;
            if (bytes + cpBytes > utf8Bytes) {
                break;
            }
            bytes += cpBytes;
            i += Character.charCount(cp);
        }
        return i;
    }

    private void dismissInputDialog() {
        Dialog dialog = inputDialog;
        inputDialog = null;
        activeEdit = null;
        latestEditSeq = 0L;
        inTextChange = false;
        if (dialog != null) {
            dialog.dismiss();
        }
    }

    private static final class SyncedEditText extends EditText {
        interface OnSelectionChangedListener {
            void onSelectionChanged(int selStart, int selEnd);
        }

        private OnSelectionChangedListener selectionChangedListener;

        SyncedEditText(Context context) {
            super(context);
        }

        void setOnSelectionChangedListener(OnSelectionChangedListener listener) {
            this.selectionChangedListener = listener;
        }

        @Override
        protected void onSelectionChanged(int selStart, int selEnd) {
            super.onSelectionChanged(selStart, selEnd);
            if (selectionChangedListener != null) {
                selectionChangedListener.onSelectionChanged(selStart, selEnd);
            }
        }
    }

    private static final class CheckMarkDrawable extends Drawable {
        private final Paint paint = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final Path path = new Path();

        CheckMarkDrawable(int color) {
            paint.setColor(color);
            paint.setStyle(Paint.Style.STROKE);
            paint.setStrokeCap(Paint.Cap.BUTT);
            paint.setStrokeJoin(Paint.Join.MITER);
        }

        @Override
        public void draw(Canvas canvas) {
            Rect b = getBounds();
            float size = Math.min(b.width(), b.height());
            if (size <= 0) {
                return;
            }
            float ox = b.left + (b.width() - size) * 0.5f;
            float oy = b.top + (b.height() - size) * 0.5f;
            paint.setStrokeWidth(size * 0.135f);

            path.reset();
            path.moveTo(ox + size * 0.17f, oy + size * 0.52f);
            path.lineTo(ox + size * 0.38f, oy + size * 0.73f);
            path.lineTo(ox + size * 0.84f, oy + size * 0.27f);
            canvas.drawPath(path, paint);
        }

        @Override
        public void setAlpha(int alpha) {
            paint.setAlpha(alpha);
        }

        @Override
        public void setColorFilter(ColorFilter colorFilter) {
            paint.setColorFilter(colorFilter);
        }

        @Override
        public int getOpacity() {
            return PixelFormat.TRANSLUCENT;
        }
    }

    private static final class ShutdownTask implements Runnable {
        private final ImGuiGLSurfaceView view;
        private final CountDownLatch latch;

        ShutdownTask(ImGuiGLSurfaceView view, CountDownLatch latch) {
            this.view = view;
            this.latch = latch;
        }

        @Override
        public void run() {
            try {
                nativeShutdown(view.viewId);
                view.glThread = null;
            } finally {
                latch.countDown();
            }
        }
    }

    private static final class TouchTask implements Runnable {
        private final long viewId;
        private final int action;
        private final float x;
        private final float y;
        private final int toolType;

        TouchTask(long viewId, int action, float x, float y, int toolType) {
            this.viewId = viewId;
            this.action = action;
            this.x = x;
            this.y = y;
            this.toolType = toolType;
        }

        @Override
        public void run() {
            nativeOnTouch(viewId, action, x, y, toolType);
        }
    }

    private static final class GenericMotionTask implements Runnable {
        private final long viewId;
        private final int action;
        private final float x;
        private final float y;
        private final float hScroll;
        private final float vScroll;
        private final int buttonState;
        private final int toolType;

        GenericMotionTask(
                long viewId, int action, float x, float y, float hScroll, float vScroll, int buttonState, int toolType) {
            this.viewId = viewId;
            this.action = action;
            this.x = x;
            this.y = y;
            this.hScroll = hScroll;
            this.vScroll = vScroll;
            this.buttonState = buttonState;
            this.toolType = toolType;
        }

        @Override
        public void run() {
            nativeOnGenericMotion(viewId, action, x, y, hScroll, vScroll, buttonState, toolType);
        }
    }

    private static final class KeyTask implements Runnable {
        private final long viewId;
        private final int keyCode;
        private final boolean down;
        private final int unicodeChar;
        private final int metaFlags;

        KeyTask(long viewId, int keyCode, boolean down, int unicodeChar, int metaFlags) {
            this.viewId = viewId;
            this.keyCode = keyCode;
            this.down = down;
            this.unicodeChar = unicodeChar;
            this.metaFlags = metaFlags;
        }

        @Override
        public void run() {
            nativeOnKey(viewId, keyCode, down, metaFlags);
            if (unicodeChar != 0) {
                nativeOnChar(viewId, unicodeChar);
            }
        }
    }

    private static final class CommitTextTask implements Runnable {
        private final long viewId;
        private final String text;

        CommitTextTask(long viewId, String text) {
            this.viewId = viewId;
            this.text = text;
        }

        @Override
        public void run() {
            int i = 0;
            while (i < text.length()) {
                int cp = Character.codePointAt(text, i);
                nativeOnChar(viewId, cp);
                i += Character.charCount(cp);
            }
        }
    }

    private static final class DeleteTextTask implements Runnable {
        private final long viewId;
        private final int count;

        DeleteTextTask(long viewId, int count) {
            this.viewId = viewId;
            this.count = count;
        }

        @Override
        public void run() {
            for (int i = 0; i < count; i++) {
                nativeOnKey(viewId, KeyEvent.KEYCODE_DEL, true, 0);
                nativeOnKey(viewId, KeyEvent.KEYCODE_DEL, false, 0);
            }
        }
    }

    private static final class KeyboardVisibilityTask implements Runnable {
        private final ImGuiGLSurfaceView view;
        private final boolean show;

        KeyboardVisibilityTask(ImGuiGLSurfaceView view, boolean show) {
            this.view = view;
            this.show = show;
        }

        @Override
        public void run() {
            InputMethodManager imm = (InputMethodManager) view.getContext()
                    .getSystemService(Context.INPUT_METHOD_SERVICE);
            if (imm == null) {
                return;
            }
            if (show) {
                if (view.overlayMode) {
                    view.setFocusable(true);
                    view.setFocusableInTouchMode(true);
                }
                view.requestFocus();
                imm.showSoftInput(view, 0);
            } else {
                imm.hideSoftInputFromWindow(view.getWindowToken(), 0);
                if (view.overlayMode) {
                    view.clearFocus();
                    view.setFocusableInTouchMode(false);
                    view.setFocusable(false);
                }
            }
        }
    }

    private static final class ImGuiInputConnection extends BaseInputConnection {
        private final ImGuiGLSurfaceView targetView;

        ImGuiInputConnection(ImGuiGLSurfaceView targetView) {
            super(targetView, false);
            this.targetView = targetView;
        }

        @Override
        public boolean commitText(CharSequence text, int newCursorPosition) {
            if (text != null && text.length() > 0) {
                targetView.queueEvent(new CommitTextTask(targetView.viewId, text.toString()));
            }
            return true;
        }

        @Override
        public boolean deleteSurroundingText(int beforeLength, int afterLength) {
            if (beforeLength > 0) {
                targetView.queueEvent(new DeleteTextTask(targetView.viewId, beforeLength));
            }
            return true;
        }
    }

    private static final class ImGuiRenderer implements GLSurfaceView.Renderer {
        private final ImGuiGLSurfaceView view;

        ImGuiRenderer(ImGuiGLSurfaceView view) {
            this.view = view;
        }

        @Override
        public void onSurfaceCreated(GL10 gl, EGLConfig config) {
            view.glThread = Thread.currentThread();
            nativeInit(
                    view.viewId,
                    view.density,
                    view.iniFilePath,
                    view.overlayMode,
                    view.transparentSurface);
        }

        @Override
        public void onSurfaceChanged(GL10 gl, int width, int height) {
            nativeResize(view.viewId, width, height);
        }

        @Override
        public void onDrawFrame(GL10 gl) {
            view.onFrameRendered(nativeRender(view.viewId));
            int action = nativeLicenseAction(view.viewId);
            if (action == 1) view.licensePaste();
            else if (action == 2) licenseLogin(nativeLicenseKey(view.viewId));
            // Settings > Config: move export/import payloads via clipboard.
            int config = nativeConfigAction(view.viewId);
            if (config == 1) {
                String exported = nativeConfigText(view.viewId);
                if (exported != null && !exported.isEmpty()) view.copyToClipboard(exported);
            } else if (config == 2) {
                String imported = view.readClipboard();
                nativeConfigImport(view.viewId, imported != null ? imported : "");
            }
        }
    }

    // Called from native UI, without blocking the render thread on network or clipboard.
    private static void licenseLogin(String key) { LicenseClient.login(key); }
    private void licensePaste() {
        post(() -> {
            android.content.ClipboardManager clipboard = (android.content.ClipboardManager)
                    getContext().getSystemService(Context.CLIPBOARD_SERVICE);
            if (clipboard == null || !clipboard.hasPrimaryClip()) return;
            android.content.ClipData clip = clipboard.getPrimaryClip();
            if (clip == null || clip.getItemCount() == 0) return;
            CharSequence text = clip.getItemAt(0).coerceToText(getContext());
            if (text != null) nativeLicensePaste(viewId, text.toString());
        });
    }
    static void licenseState(boolean valid, String message, long expiry, long remaining) {
        nativeLicenseState(valid, message, expiry, remaining);
    }
    // Settings > Config: clipboard helpers for export/import (no storage
    // permissions needed; called from the render thread next to the poll).
    private void copyToClipboard(String text) {
        android.content.ClipboardManager clipboard = (android.content.ClipboardManager)
                getContext().getSystemService(Context.CLIPBOARD_SERVICE);
        if (clipboard != null) {
            clipboard.setPrimaryClip(android.content.ClipData.newPlainText("voidmod", text));
        }
    }
    private String readClipboard() {
        android.content.ClipboardManager clipboard = (android.content.ClipboardManager)
                getContext().getSystemService(Context.CLIPBOARD_SERVICE);
        if (clipboard == null || !clipboard.hasPrimaryClip()) return null;
        android.content.ClipData clip = clipboard.getPrimaryClip();
        if (clip == null || clip.getItemCount() == 0) return null;
        CharSequence text = clip.getItemAt(0).coerceToText(getContext());
        return text != null ? text.toString() : null;
    }
    private static native int nativeLicenseAction(long viewId);
    private static native String nativeLicenseKey(long viewId);
    private static native void nativeLicenseState(boolean valid, String message, long expiry, long remaining);
    private static native void nativeLicensePaste(long viewId, String text);
    // Config handshake with native_imgui.cpp (Settings page).
    private static native int nativeConfigAction(long viewId);
    private static native String nativeConfigText(long viewId);
    private static native void nativeConfigImport(long viewId, String text);

    // Registered from JNI_OnLoad (RegisterNatives) - not an exported Java_*
    // symbol. LicenseClient reads endpoint/slug/version/key through this so
    // none of those values ever exist as strings in classes.dex.
    static native String nativeLicenseConfig(int index);

    // Registered from JNI_OnLoad (RegisterNatives) - not an exported Java_*
    // symbol. LicenseClient reads endpoint/slug/version/key through this so
    // none of those values ever exist as strings in classes.dex.
    static native String nativeLicenseConfig(int index);

    private static native void nativeInit(
            long viewId, float density, String iniPath,
            boolean transparentOverlay, boolean transparentSurface);

    private static native void nativeResize(long viewId, int width, int height);

    private static native boolean nativeRender(long viewId);

    private static native void nativeShutdown(long viewId);

    private static native boolean nativeIsPointOnMenu(float x, float y);

    private static native void nativeOnTouch(long viewId, int action, float x, float y, int toolType);

    private static native void nativeOnGenericMotion(
            long viewId, int action, float x, float y, float hScroll, float vScroll, int buttonState, int toolType);

    private static native void nativeOnKey(long viewId, int keyCode, boolean down, int metaFlags);

    private static native void nativeOnChar(long viewId, int codePoint);

    private static native String nativeGetInputText();

    private static native int nativeGetInputCursor();

    private static native int nativeGetInputFlags();

    private static native long nativeGetAckInputSeq();

    private static native void nativeQueueTextEdit(long seq, int delStart, int delLen, String insertText);

    private static native void nativeSetInputSelection(int selStart, int selEnd);

    private static native void nativeCommitInputText();

    private static native void nativeCancelInputText();
}
