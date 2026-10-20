package com.winrecomp.farthest;

import android.app.Presentation;
import android.content.Context;
import android.content.SharedPreferences;
import android.graphics.Color;
import android.graphics.Typeface;
import android.graphics.drawable.GradientDrawable;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.util.TypedValue;
import android.view.Display;
import android.view.Gravity;
import android.view.View;
import android.view.ViewGroup;
import android.view.Window;
import android.view.WindowInsets;
import android.view.WindowInsetsController;
import android.view.WindowManager;
import android.widget.FrameLayout;
import android.widget.GridLayout;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;

/** Lower-screen companion: story log, quick actions and help (touch only; never takes key focus). */
final class CompanionPresentation extends Presentation {
    private static final int BG = 0xff0c1626, PANEL = 0xff15243a, ACCENT = 0xff7fd0ff, TEXT = 0xffeef4fb, DIM = 0xff8da2bb;
    private static final int[] SIZES = {16, 19, 23};

    private final Handler handler = new Handler(Looper.getMainLooper());
    private final SharedPreferences prefs;
    private LinearLayout logList;
    private ScrollView logScroll;
    private final View[] pages = new View[3];
    private final TextView[] tabs = new TextView[3];
    private long lastSerial;
    private boolean skipping;
    private TextView skipButton;
    private int textSize;

    CompanionPresentation(Context outer, Display display) {
        super(outer, display);
        prefs = outer.getSharedPreferences("companion", Context.MODE_PRIVATE);
        textSize = SIZES[Math.max(0, Math.min(2, prefs.getInt("size", 1)))];
    }

    private int dp(float v) { return (int) TypedValue.applyDimension(TypedValue.COMPLEX_UNIT_DIP, v, getContext().getResources().getDisplayMetrics()); }

    private GradientDrawable box(int fill, int stroke) {
        GradientDrawable g = new GradientDrawable();
        g.setColor(fill); g.setCornerRadius(dp(8));
        if (stroke != 0) g.setStroke(dp(1), stroke);
        return g;
    }

    private TextView label(String s, float sp, int color) {
        TextView t = new TextView(getContext());
        t.setText(s); t.setTextSize(sp); t.setTextColor(color);
        return t;
    }

    @Override protected void onCreate(Bundle state) {
        super.onCreate(state);
        Window window = getWindow();
        if (window != null) {
            // The gamepad must keep driving the top screen.
            window.addFlags(WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE | WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
            window.setBackgroundDrawable(new android.graphics.drawable.ColorDrawable(BG));
        }
        LinearLayout root = new LinearLayout(getContext());
        root.setOrientation(LinearLayout.VERTICAL);
        root.setBackgroundColor(BG);
        root.setPadding(dp(10), dp(8), dp(10), dp(8));

        TextView title = label("最果てのイマ  COMPLETE", 14, DIM);
        title.setTypeface(Typeface.DEFAULT_BOLD);
        root.addView(title);

        LinearLayout tabBar = new LinearLayout(getContext());
        tabBar.setPadding(0, dp(6), 0, dp(6));
        String[] names = {"文本记录", "快捷操作", "操作说明"};
        for (int i = 0; i < 3; i++) {
            final int index = i;
            TextView t = label(names[i], 17, TEXT);
            t.setGravity(Gravity.CENTER);
            t.setPadding(0, dp(10), 0, dp(10));
            t.setOnClickListener(v -> select(index));
            LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1);
            lp.setMargins(dp(3), 0, dp(3), 0);
            tabBar.addView(t, lp);
            tabs[i] = t;
        }
        root.addView(tabBar);

        FrameLayout content = new FrameLayout(getContext());
        pages[0] = buildLog();
        pages[1] = buildActions();
        pages[2] = buildHelp();
        for (View p : pages) content.addView(p, new FrameLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));
        root.addView(content, new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, 0, 1));
        setContentView(root);
        if (window != null && Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            WindowInsetsController c = window.getInsetsController();
            if (c != null) { c.hide(WindowInsets.Type.systemBars()); c.setSystemBarsBehavior(WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE); }
        }
        select(prefs.getInt("tab", 0));
        handler.post(poll);
    }

    @Override protected void onStop() { handler.removeCallbacks(poll); super.onStop(); }

    private void select(int index) {
        for (int i = 0; i < 3; i++) {
            pages[i].setVisibility(i == index ? View.VISIBLE : View.GONE);
            tabs[i].setBackground(box(i == index ? 0xff23486e : PANEL, i == index ? ACCENT : 0));
            tabs[i].setTextColor(i == index ? Color.WHITE : DIM);
        }
        prefs.edit().putInt("tab", index).apply();
    }

    // ---- story log ------------------------------------------------------------------
    private View buildLog() {
        logScroll = new ScrollView(getContext());
        logList = new LinearLayout(getContext());
        logList.setOrientation(LinearLayout.VERTICAL);
        logScroll.addView(logList);
        TextView empty = label("剧情文字会显示在这里。", textSize, DIM);
        empty.setTag("empty");
        empty.setPadding(dp(6), dp(12), dp(6), dp(12));
        logList.addView(empty);
        return logScroll;
    }

    private final Runnable poll = new Runnable() {
        @Override public void run() {
            try {
                String[] lines = Companion.nativeLines(lastSerial);
                for (String l : lines) {
                    int tab = l.indexOf('\t');
                    if (tab < 0) continue;
                    lastSerial = Long.parseLong(l.substring(0, tab));
                    addEntry(l.substring(tab + 1));
                }
                for (int n = Companion.nativeTakeTabRequests(); n > 0; n--) nextTab();
            } catch (Throwable ignored) { }
            handler.postDelayed(this, 200);
        }
    };

    private void addEntry(String text) {
        View first = logList.getChildCount() > 0 ? logList.getChildAt(0) : null;
        if (first != null && "empty".equals(first.getTag())) logList.removeViewAt(0);
        if (logList.getChildCount() > 0) logList.getChildAt(0).setBackground(box(PANEL, 0));
        // A dialogue page starts with the speaker's name row followed by 「…」.
        String name = null, body = text;
        int nl = text.indexOf('\n');
        if (nl > 0 && nl + 1 < text.length()) {
            char c = text.charAt(nl + 1);
            if (c == '「' || c == '『' || c == '（') { name = text.substring(0, nl); body = text.substring(nl + 1); }
        }
        body = body.replace("\n　", "\n").replace("\n", "");
        if (body.startsWith("　")) body = body.substring(1);
        LinearLayout entry = new LinearLayout(getContext());
        entry.setOrientation(LinearLayout.VERTICAL);
        entry.setPadding(dp(10), dp(8), dp(10), dp(8));
        entry.setBackground(box(0xff1d3654, ACCENT));
        if (name != null) {
            TextView n = label(name, textSize - 3, ACCENT);
            n.setTypeface(Typeface.DEFAULT_BOLD);
            entry.addView(n);
        }
        TextView b = label(body, textSize, TEXT);
        b.setLineSpacing(0, 1.15f);
        b.setTag("body");
        entry.addView(b);
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        lp.setMargins(0, 0, 0, dp(6));
        logList.addView(entry, 0, lp);
        while (logList.getChildCount() > 400) logList.removeViewAt(logList.getChildCount() - 1);
        logScroll.scrollTo(0, 0);
    }

    // ---- quick actions --------------------------------------------------------------
    private static int clickAt(int x, int y) { return -1000000 - (x * 1000 + y); }

    private TextView button(String text, Runnable run) {
        TextView t = label(text, 17, TEXT);
        t.setGravity(Gravity.CENTER);
        t.setPadding(dp(4), dp(14), dp(4), dp(14));
        t.setBackground(box(PANEL, 0xff2e4a6e));
        t.setOnClickListener(v -> run.run());
        return t;
    }

    private View buildActions() {
        ScrollView scroll = new ScrollView(getContext());
        GridLayout grid = new GridLayout(getContext());
        grid.setColumnCount(3);
        Object[][] items = {
            {"前进", clickAt(400, 520)}, {"存档", 40008}, {"读档", 40007},
            {"历史记录", 40030}, {"自动", clickAt(389, 591)}, {"快进", 0},
            {"隐藏文字", 40010}, {"右键菜单", -2}, {"章节历史", 40197},
            {"自动存档 A", 40027}, {"自动存档 B", 40028}, {"自动存档 C", 40029},
            {"BGM 开关", 40003}, {"音效 开关", 40004}, {"语音 开关", 40077},
            {"系统音 开关", 40076}, {"返回标题", 40009}, {"结束游戏", 40196},
        };
        for (Object[] it : items) {
            final String name = (String) it[0];
            final int action = (Integer) it[1];
            TextView b;
            if (name.equals("快进")) {
                b = button(name, () -> {
                    skipping = !skipping;
                    Companion.nativeAction(skipping ? -3 : -4);
                    skipButton.setBackground(box(skipping ? 0xff3a6ea5 : PANEL, skipping ? ACCENT : 0xff2e4a6e));
                });
                skipButton = b;
            } else {
                b = button(name, () -> Companion.nativeAction(action));
            }
            GridLayout.LayoutParams lp = new GridLayout.LayoutParams(GridLayout.spec(GridLayout.UNDEFINED, 1f), GridLayout.spec(GridLayout.UNDEFINED, 1f));
            lp.width = 0;
            lp.setMargins(dp(4), dp(4), dp(4), dp(4));
            grid.addView(b, lp);
        }
        scroll.addView(grid);
        return scroll;
    }

    // ---- help + settings --------------------------------------------------------------
    private View buildHelp() {
        ScrollView scroll = new ScrollView(getContext());
        LinearLayout col = new LinearLayout(getContext());
        col.setOrientation(LinearLayout.VERTICAL);
        col.setPadding(dp(6), dp(4), dp(6), dp(4));

        LinearLayout sizeRow = new LinearLayout(getContext());
        sizeRow.setGravity(Gravity.CENTER_VERTICAL);
        sizeRow.addView(label("文字大小", 17, TEXT), new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1));
        String[] sizeNames = {"小", "中", "大"};
        TextView[] sizeButtons = new TextView[3];
        for (int i = 0; i < 3; i++) {
            final int index = i;
            sizeButtons[i] = button(sizeNames[i], () -> {
                textSize = SIZES[index];
                prefs.edit().putInt("size", index).apply();
                for (int k = 0; k < 3; k++) sizeButtons[k].setBackground(box(k == index ? 0xff23486e : PANEL, k == index ? ACCENT : 0xff2e4a6e));
                for (int k = 0; k < logList.getChildCount(); k++) {
                    View e = logList.getChildAt(k);
                    if (e instanceof LinearLayout) {
                        LinearLayout l = (LinearLayout) e;
                        for (int j = 0; j < l.getChildCount(); j++) {
                            TextView t = (TextView) l.getChildAt(j);
                            t.setTextSize("body".equals(t.getTag()) ? textSize : textSize - 3);
                        }
                    }
                }
            });
            LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(dp(64), ViewGroup.LayoutParams.WRAP_CONTENT);
            lp.setMargins(dp(4), 0, 0, 0);
            sizeRow.addView(sizeButtons[i], lp);
            if (SIZES[i] == textSize) sizeButtons[i].setBackground(box(0xff23486e, ACCENT));
        }
        col.addView(sizeRow);

        String help =
            "触摸（上屏）\n" +
            "  单指点按：左键（推进文字、点按钮）\n" +
            "  第二根手指点按：右键（菜单 / 取消）\n" +
            "\n手柄\n" +
            "  A：在光标处点击（推进文字、选择）\n" +
            "  B：右键（打开菜单 / 取消）\n" +
            "  左摇杆 / 方向键：移动光标\n" +
            "  X：隐藏文字窗口     Y：历史记录\n" +
            "  L1：自动模式     R1（按住）：快进\n" +
            "  Start：右键菜单     Select：切换下屏页面\n" +
            "\n下屏\n" +
            "  文本记录：最新的在最上面，人名单独显示。\n" +
            "  快捷操作：存读档、自动、快进、音量开关等。\n" +
            "\n说明\n" +
            "  游戏内的“设定”窗口暂未实现，使用默认设置。\n" +
            "  存档位于 Android/data/com.winrecomp.farthest/files/WinRecompUser。";
        TextView t = label(help, 16, TEXT);
        t.setLineSpacing(0, 1.2f);
        t.setPadding(0, dp(14), 0, 0);
        col.addView(t);
        scroll.addView(col);
        return scroll;
    }

    /** Called from the native side through MainActivity for the Select button. */
    void nextTab() {
        for (int i = 0; i < 3; i++) if (pages[i].getVisibility() == View.VISIBLE) { select((i + 1) % 3); return; }
    }
}
