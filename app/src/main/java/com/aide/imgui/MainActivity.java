package com.aide.imgui;

import android.app.Activity;
import android.app.Application;
import android.content.ClipData;
import android.content.ClipboardManager;
import android.content.Context;
import android.content.ContextWrapper;
import android.content.res.ColorStateList;
import android.graphics.Canvas;
import android.graphics.ColorFilter;
import android.graphics.Paint;
import android.graphics.Path;
import android.graphics.PixelFormat;
import android.graphics.Rect;
import android.graphics.RectF;
import android.graphics.Typeface;
import android.graphics.drawable.Drawable;
import android.graphics.drawable.GradientDrawable;
import android.graphics.drawable.RippleDrawable;
import android.os.Build;
import android.os.Bundle;
import android.text.SpannableStringBuilder;
import android.text.Spanned;
import android.text.style.ForegroundColorSpan;
import android.text.style.TypefaceSpan;
import android.util.TypedValue;
import android.view.Gravity;
import android.view.View;
import android.view.ViewGroup;
import android.view.WindowInsets;
import android.widget.FrameLayout;
import android.widget.HorizontalScrollView;
import android.widget.ImageView;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;
import android.widget.Toast;

public class MainActivity extends Activity {

    private static final String OVERLAY_TAG = "aide_imgui_overlay";
    private static final String INVOKE_SNIPPET =
            "invoke-static {p0}, Lcom/aide/imgui/MainActivity;->Start(Landroid/content/Context;)V";
    private static final String IF_MAIN_LAUNCHER_REGEX =
            "<intent-filter\\b[^>]*>(?:(?!</intent-filter>).)*?(?:"
            + "<action\\b[^>]*?\\sandroid:name\\s*=\\s*\"android\\.intent\\.action\\.MAIN\""
            + "[^>]*>(?:(?!</intent-filter>).)*?"
            + "<category\\b[^>]*?\\sandroid:name\\s*=\\s*\"android\\.intent\\.category\\.(?:LAUNCHER|LEANBACK_LAUNCHER)\""
            + "|<category\\b[^>]*?\\sandroid:name\\s*=\\s*\"android\\.intent\\.category\\.(?:LAUNCHER|LEANBACK_LAUNCHER)\""
            + "[^>]*>(?:(?!</intent-filter>).)*?"
            + "<action\\b[^>]*?\\sandroid:name\\s*=\\s*\"android\\.intent\\.action\\.MAIN\")";
    private static final String MAIN_ACTIVITY_REGEX =
            "(?s)<activity(?=[\\s>])[^>]*?\\sandroid:name\\s*=\\s*\"([^\"]+)\""
            + "(?=[^>]*?(?<!/)>(?:(?!</?activity(?:-alias)?[\\s>]).)*?" + IF_MAIN_LAUNCHER_REGEX + ")"
            + "|<activity-alias(?=[\\s>])[^>]*?\\sandroid:targetActivity\\s*=\\s*\"([^\"]+)\""
            + "(?=[^>]*?(?<!/)>(?:(?!</?activity(?:-alias)?[\\s>]).)*?" + IF_MAIN_LAUNCHER_REGEX + ")";
    private ImGuiGLSurfaceView glView;

    static Activity unwrapActivity(Context context) {
        while (context instanceof ContextWrapper) {
            if (context instanceof Activity) {
                return (Activity) context;
            }
            context = ((ContextWrapper) context).getBaseContext();
        }
        return (context instanceof Activity) ? (Activity) context : null;
    }

    public static void Start(Context context) {
        Activity activity = unwrapActivity(context);
        if (activity == null) {
            return;
        }
        View decorView = activity.getWindow().getDecorView();
        decorView.post(new AttachOverlayTask(activity));
    }

    private static int dp(float density, float value) {
        return (int) (value * density + 0.5f);
    }

    private View buildInstructionBackground() {
        final float density = getResources().getDisplayMetrics().density;

        final ScrollView scrollView = new ScrollView(this);
        scrollView.setFillViewport(true);
        scrollView.setBackgroundColor(0xFF0B0F17);
        scrollView.setVerticalScrollBarEnabled(false);

        final LinearLayout wrapper = new LinearLayout(this);
        wrapper.setOrientation(LinearLayout.VERTICAL);
        wrapper.setGravity(Gravity.BOTTOM);
        final int pad = dp(density, 16);
        wrapper.setPadding(pad, pad, pad, pad);
        scrollView.addView(wrapper, new ScrollView.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));

        GradientDrawable cardBg = new GradientDrawable();
        cardBg.setColor(0xFF141A24);
        cardBg.setCornerRadius(dp(density, 16));
        cardBg.setStroke(Math.max(1, dp(density, 1)), 0xFF232C3D);

        LinearLayout card = new LinearLayout(this);
        card.setOrientation(LinearLayout.VERTICAL);
        card.setBackground(cardBg);
        card.setElevation(dp(density, 8));
        int cardPad = dp(density, 18);
        card.setPadding(cardPad, cardPad, cardPad, cardPad);
        wrapper.addView(card, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));

        TextView kicker = new TextView(this);
        kicker.setText("OVERLAY GUIDE");
        kicker.setTextColor(0xFF38BDF8);
        kicker.setTextSize(TypedValue.COMPLEX_UNIT_SP, 10.5f);
        kicker.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        kicker.setLetterSpacing(0.10f);
        card.addView(kicker, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT));

        TextView title = new TextView(this);
        title.setText("Use ImGui Inside a Game");
        title.setTextColor(0xFFF8FAFC);
        title.setTextSize(TypedValue.COMPLEX_UNIT_SP, 18);
        title.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        LinearLayout.LayoutParams titleParams = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        titleParams.topMargin = dp(density, 4);
        card.addView(title, titleParams);

        View divider = new View(this);
        divider.setBackgroundColor(0xFF202938);
        LinearLayout.LayoutParams divParams = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, Math.max(1, dp(density, 0.75f)));
        divParams.topMargin = dp(density, 12);
        divParams.bottomMargin = dp(density, 12);
        card.addView(divider, divParams);

        addStepRow(card, density, "1", formatStep(
                "Add ", "libnative_imgui.so", " inside the game's ", "lib/<abi>/", " folder."));
        addStepRow(card, density, "2", formatStep(
                "Add this APK's ", "classes.dex", " into the game's classes folder."));
        addStepRow(card, density, "3", formatStep(
                "Call inside the game's ", "MainActivity.onCreate()", ":"));

        addCodeSnippetBox(card, density, 12, "SMALI", "invoke",
                INVOKE_SNIPPET, "Copied invoke code");
        addCodeSnippetBox(card, density, 10, "GET MAINACTIVITY FROM THE GAME (REGEX)", "mainactivity_regex",
                MAIN_ACTIVITY_REGEX, "Copied MainActivity regex");

        scrollView.setOnApplyWindowInsetsListener(new View.OnApplyWindowInsetsListener() {
            @Override
            public WindowInsets onApplyWindowInsets(View v, WindowInsets insets) {
                int left = 0;
                int top = 0;
                int right = 0;
                int bottom = 0;
                if (Build.VERSION.SDK_INT >= 30) {
                    left = insets.getInsets(
                            WindowInsets.Type.systemBars() | WindowInsets.Type.displayCutout()).left;
                    top = insets.getInsets(
                            WindowInsets.Type.systemBars() | WindowInsets.Type.displayCutout()).top;
                    right = insets.getInsets(
                            WindowInsets.Type.systemBars() | WindowInsets.Type.displayCutout()).right;
                    bottom = insets.getInsets(
                            WindowInsets.Type.systemBars() | WindowInsets.Type.displayCutout()).bottom;
                } else {
                    left = insets.getSystemWindowInsetLeft();
                    top = insets.getSystemWindowInsetTop();
                    right = insets.getSystemWindowInsetRight();
                    bottom = insets.getSystemWindowInsetBottom();
                }
                wrapper.setPadding(pad + left, pad + top, pad + right, pad + bottom);
                return insets;
            }
        });

        return scrollView;
    }

    private void addCodeSnippetBox(LinearLayout parent, float density, float topMarginDp,
                                   String headerLabel, final String clipLabel,
                                   final String snippet, final String toastMessage) {
        GradientDrawable codeBg = new GradientDrawable();
        codeBg.setColor(0xFF090D14);
        codeBg.setCornerRadius(dp(density, 10));
        codeBg.setStroke(Math.max(1, dp(density, 1)), 0xFF1E293B);

        LinearLayout codeBox = new LinearLayout(this);
        codeBox.setOrientation(LinearLayout.VERTICAL);
        codeBox.setBackground(codeBg);
        int codePad = dp(density, 12);
        codeBox.setPadding(codePad, dp(density, 10), codePad, codePad);
        LinearLayout.LayoutParams codeBoxParams = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        codeBoxParams.topMargin = dp(density, topMarginDp);
        parent.addView(codeBox, codeBoxParams);

        LinearLayout codeHeader = new LinearLayout(this);
        codeHeader.setOrientation(LinearLayout.HORIZONTAL);
        codeHeader.setGravity(Gravity.CENTER_VERTICAL);
        codeBox.addView(codeHeader, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));

        TextView codeLang = new TextView(this);
        codeLang.setText(headerLabel);
        codeLang.setTextColor(0xFF64748B);
        codeLang.setTextSize(TypedValue.COMPLEX_UNIT_SP, 10);
        codeLang.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        codeLang.setLetterSpacing(0.10f);
        codeHeader.addView(codeLang, new LinearLayout.LayoutParams(
                0, ViewGroup.LayoutParams.WRAP_CONTENT, 1.0f));

        GradientDrawable btnShape = new GradientDrawable();
        btnShape.setColor(0xFF1E293B);
        btnShape.setCornerRadius(dp(density, 8));
        btnShape.setStroke(Math.max(1, dp(density, 0.75f)), 0xFF334155);
        RippleDrawable btnBg = new RippleDrawable(
                ColorStateList.valueOf(0x3338BDF8), btnShape, null);

        final CopyIconDrawable copyIcon = new CopyIconDrawable(0xFF7DD3FC, 0xFF4ADE80);
        final ImageView copyBtn = new ImageView(this);
        copyBtn.setScaleType(ImageView.ScaleType.FIT_CENTER);
        copyBtn.setImageDrawable(copyIcon);
        copyBtn.setContentDescription("Copy " + headerLabel);
        copyBtn.setBackground(btnBg);
        int iconPad = dp(density, 7);
        copyBtn.setPadding(iconPad, iconPad, iconPad, iconPad);
        final Runnable resetCopyIcon = new Runnable() {
            @Override
            public void run() {
                copyIcon.setCopied(false);
            }
        };
        copyBtn.setOnClickListener(new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                ClipboardManager cm = (ClipboardManager) getSystemService(Context.CLIPBOARD_SERVICE);
                if (cm != null) {
                    cm.setPrimaryClip(ClipData.newPlainText(clipLabel, snippet));
                    copyBtn.removeCallbacks(resetCopyIcon);
                    copyIcon.setCopied(true);
                    copyBtn.postDelayed(resetCopyIcon, 1500L);
                    Toast.makeText(MainActivity.this, toastMessage, Toast.LENGTH_SHORT).show();
                }
            }
        });
        int btnSize = dp(density, 32);
        codeHeader.addView(copyBtn, new LinearLayout.LayoutParams(btnSize, btnSize));

        HorizontalScrollView codeScroll = new HorizontalScrollView(this);
        codeScroll.setFillViewport(true);
        codeScroll.setOverScrollMode(View.OVER_SCROLL_IF_CONTENT_SCROLLS);
        LinearLayout.LayoutParams codeScrollParams = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        codeScrollParams.topMargin = dp(density, 8);
        codeBox.addView(codeScroll, codeScrollParams);

        TextView codeText = new TextView(this);
        codeText.setText(snippet);
        codeText.setTextColor(0xFF7DD3FC);
        codeText.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12);
        codeText.setTypeface(Typeface.MONOSPACE);
        codeText.setSingleLine(true);
        codeText.setHorizontallyScrolling(true);
        codeText.setPadding(0, 0, 0, dp(density, 4));
        codeScroll.addView(codeText, new HorizontalScrollView.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT));
    }

    private static CharSequence formatStep(String... parts) {
        SpannableStringBuilder sb = new SpannableStringBuilder();
        for (int i = 0; i < parts.length; i++) {
            int start = sb.length();
            sb.append(parts[i]);
            int end = sb.length();
            if ((i & 1) == 1) {
                sb.setSpan(new ForegroundColorSpan(0xFFF1F5F9), start, end, Spanned.SPAN_EXCLUSIVE_EXCLUSIVE);
                sb.setSpan(new TypefaceSpan("monospace"), start, end, Spanned.SPAN_EXCLUSIVE_EXCLUSIVE);
            }
        }
        return sb;
    }

    private void addStepRow(LinearLayout parent, float density, String number, CharSequence text) {
        LinearLayout row = new LinearLayout(this);
        row.setOrientation(LinearLayout.HORIZONTAL);
        row.setGravity(Gravity.CENTER_VERTICAL);
        LinearLayout.LayoutParams rowLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        rowLp.topMargin = dp(density, 10);
        parent.addView(row, rowLp);

        GradientDrawable badgeBg = new GradientDrawable();
        badgeBg.setShape(GradientDrawable.OVAL);
        badgeBg.setColor(0xFF1E293B);
        badgeBg.setStroke(Math.max(1, dp(density, 0.75f)), 0xFF334155);

        TextView badge = new TextView(this);
        badge.setText(number);
        badge.setGravity(Gravity.CENTER);
        badge.setTextColor(0xFF38BDF8);
        badge.setTextSize(TypedValue.COMPLEX_UNIT_SP, 11.5f);
        badge.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        badge.setBackground(badgeBg);
        int badgeSize = dp(density, 22);
        LinearLayout.LayoutParams badgeLp = new LinearLayout.LayoutParams(badgeSize, badgeSize);
        badgeLp.rightMargin = dp(density, 10);
        row.addView(badge, badgeLp);

        TextView tv = new TextView(this);
        tv.setText(text);
        tv.setTextColor(0xFFB6C2D2);
        tv.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13.5f);
        tv.setLineSpacing(dp(density, 3), 1.0f);
        row.addView(tv, new LinearLayout.LayoutParams(
                0, ViewGroup.LayoutParams.WRAP_CONTENT, 1.0f));
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);

        FrameLayout root = new FrameLayout(this);
        root.addView(buildInstructionBackground(), new FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));

        glView = new ImGuiGLSurfaceView(this, false, true, true);
        root.addView(glView, new FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));

        setContentView(root);
    }

    @Override
    protected void onResume() {
        super.onResume();
        if (glView != null) {
            glView.onResume();
        }
    }

    @Override
    protected void onPause() {
        super.onPause();
        if (glView != null) {
            glView.onPause();
        }
    }

    @Override
    protected void onDestroy() {
        if (glView != null) {
            glView.shutdown();
        }
        super.onDestroy();
    }

    private static final class AttachOverlayTask implements Runnable {
        private final Activity activity;

        AttachOverlayTask(Activity activity) {
            this.activity = activity;
        }

        @Override
        public void run() {
            if (activity.isFinishing() || activity.isDestroyed()) {
                return;
            }
            View decorView = activity.getWindow().getDecorView();
            if (decorView.findViewWithTag(OVERLAY_TAG) != null) {
                return;
            }

            ImGuiGLSurfaceView overlay = new ImGuiGLSurfaceView(activity, true);
            overlay.setTag(OVERLAY_TAG);
            activity.addContentView(
                    overlay,
                    new ViewGroup.LayoutParams(
                            ViewGroup.LayoutParams.MATCH_PARENT,
                            ViewGroup.LayoutParams.MATCH_PARENT));

            Application app = activity.getApplication();
            if (app != null) {
                app.registerActivityLifecycleCallbacks(new OverlayLifecycleCallbacks(app, activity, overlay));
            }
        }
    }

    private static final class OverlayLifecycleCallbacks implements Application.ActivityLifecycleCallbacks {
        private final Application application;
        private final Activity targetActivity;
        private final ImGuiGLSurfaceView glView;

        OverlayLifecycleCallbacks(Application application, Activity targetActivity, ImGuiGLSurfaceView glView) {
            this.application = application;
            this.targetActivity = targetActivity;
            this.glView = glView;
        }

        @Override
        public void onActivityCreated(Activity activity, Bundle savedInstanceState) {
        }

        @Override
        public void onActivityStarted(Activity activity) {
        }

        @Override
        public void onActivityResumed(Activity activity) {
            if (activity == targetActivity) {
                glView.onResume();
            }
        }

        @Override
        public void onActivityPaused(Activity activity) {
            if (activity == targetActivity) {
                glView.onPause();
            }
        }

        @Override
        public void onActivityStopped(Activity activity) {
        }

        @Override
        public void onActivitySaveInstanceState(Activity activity, Bundle outState) {
        }

        @Override
        public void onActivityDestroyed(Activity activity) {
            if (activity == targetActivity) {
                application.unregisterActivityLifecycleCallbacks(this);
                glView.shutdown();
            }
        }
    }

    private static final class CopyIconDrawable extends Drawable {
        private final Paint paint = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final Path path = new Path();
        private final RectF frontRect = new RectF();
        private final int normalColor;
        private final int copiedColor;
        private boolean copied = false;

        CopyIconDrawable(int normalColor, int copiedColor) {
            this.normalColor = normalColor;
            this.copiedColor = copiedColor;
            paint.setStyle(Paint.Style.STROKE);
            paint.setStrokeCap(Paint.Cap.ROUND);
            paint.setStrokeJoin(Paint.Join.ROUND);
        }

        void setCopied(boolean copied) {
            if (this.copied != copied) {
                this.copied = copied;
                invalidateSelf();
            }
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
            paint.setStrokeWidth(size * 0.095f);

            if (copied) {
                paint.setColor(copiedColor);
                path.reset();
                path.moveTo(ox + size * 0.18f, oy + size * 0.52f);
                path.lineTo(ox + size * 0.40f, oy + size * 0.74f);
                path.lineTo(ox + size * 0.84f, oy + size * 0.28f);
                canvas.drawPath(path, paint);
                return;
            }

            paint.setColor(normalColor);
            float corner = size * 0.10f;
            frontRect.set(
                    ox + size * 0.38f,
                    oy + size * 0.38f,
                    ox + size * 0.84f,
                    oy + size * 0.84f);
            canvas.drawRoundRect(frontRect, corner, corner, paint);

            path.reset();
            path.moveTo(ox + size * 0.27f, oy + size * 0.64f);
            path.lineTo(ox + size * 0.24f, oy + size * 0.64f);
            path.quadTo(ox + size * 0.16f, oy + size * 0.64f, ox + size * 0.16f, oy + size * 0.56f);
            path.lineTo(ox + size * 0.16f, oy + size * 0.24f);
            path.quadTo(ox + size * 0.16f, oy + size * 0.16f, ox + size * 0.24f, oy + size * 0.16f);
            path.lineTo(ox + size * 0.56f, oy + size * 0.16f);
            path.quadTo(ox + size * 0.64f, oy + size * 0.16f, ox + size * 0.64f, oy + size * 0.24f);
            path.lineTo(ox + size * 0.64f, oy + size * 0.27f);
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
}
