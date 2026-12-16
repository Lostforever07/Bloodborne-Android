package com.ducvd89.bloodborne;

import android.app.Activity;
import android.app.ActivityManager;
import android.app.AlertDialog;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.SharedPreferences;
import android.graphics.Color;
import android.graphics.Typeface;
import android.graphics.drawable.GradientDrawable;
import android.os.BatteryManager;
import android.os.Debug;
import android.os.Handler;
import android.os.Looper;
import android.os.SystemClock;
import android.text.SpannableStringBuilder;
import android.text.Spanned;
import android.text.style.ForegroundColorSpan;
import android.util.TypedValue;
import android.view.Gravity;
import android.view.View;
import android.widget.FrameLayout;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.SeekBar;
import android.widget.Switch;
import android.widget.TextView;
import java.io.BufferedReader;
import java.io.FileReader;
import java.util.ArrayList;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.function.IntSupplier;

final class PerformanceHud {
    private static final String PREF = "bbport_hud";
    private static final String K_ON = "hud_on";
    private static final String K_LEFT = "hud_left";
    private static final String K_FPS = "hud_fps";
    private static final String K_MS = "hud_ms";
    private static final String K_GPU = "hud_gpu";
    private static final String K_CPU = "hud_cpu";
    private static final String K_TEMP = "hud_temp";
    private static final String K_APP_RAM = "hud_app_ram";
    private static final String K_TOT_RAM = "hud_tot_ram";

    private final Activity activity;
    private final IntSupplier gamePidSupplier;
    private final TouchControllerOverlay touchOverlay;
    private final SharedPreferences prefs;
    private final TextView hudView;
    private final Handler handler = new Handler(Looper.getMainLooper());
    private long lastFrames = -1;
    private long lastTimeMs = 0;
    private double lastFps = 0;
    private double lastFrameMs = 0;
    private boolean running = false;

    private final Runnable ticker = new Runnable() {
        @Override public void run() {
            if (!running) return;
            updateText();
            handler.postDelayed(this, 500);
        }
    };

    PerformanceHud(Activity activity, IntSupplier gamePidSupplier, TouchControllerOverlay touchOverlay) {
        this.activity = activity;
        this.gamePidSupplier = gamePidSupplier;
        this.touchOverlay = touchOverlay;
        this.prefs = activity.getSharedPreferences(PREF, Context.MODE_PRIVATE);

        hudView = new TextView(activity);
        hudView.setTypeface(Typeface.MONOSPACE);
        hudView.setTextSize(TypedValue.COMPLEX_UNIT_SP, 11);
        hudView.setTextColor(0xFFECECEC);
        hudView.setLineSpacing(dp(1), 1.0f);
        hudView.setPadding(dp(8), dp(6), dp(8), dp(6));
        hudView.setClickable(false);
        hudView.setFocusable(false);
        hudView.setGravity(Gravity.END);

        GradientDrawable bg = new GradientDrawable();
        bg.setColor(0xB80E1015);
        bg.setCornerRadius(dp(8));
        bg.setStroke(dp(1), 0x44C6AD76);
        hudView.setBackground(bg);

        hudView.addOnAttachStateChangeListener(new View.OnAttachStateChangeListener() {
            @Override public void onViewAttachedToWindow(View v) { applyLive(); }
            @Override public void onViewDetachedFromWindow(View v) { stop(); }
        });
    }

    View view() { return hudView; }

    FrameLayout.LayoutParams layoutParams() {
        boolean left = prefs.getBoolean(K_LEFT, false);
        FrameLayout.LayoutParams lp = new FrameLayout.LayoutParams(
            FrameLayout.LayoutParams.WRAP_CONTENT,
            FrameLayout.LayoutParams.WRAP_CONTENT,
            Gravity.TOP | (left ? Gravity.START : Gravity.END)
        );
        int m = dp(10);
        lp.setMargins(m, m, m, m);
        return lp;
    }

    private int dp(int v) {
        return Math.round(v * activity.getResources().getDisplayMetrics().density);
    }

    private boolean isOn(String key, boolean def) { return prefs.getBoolean(key, def); }

    void applyLive() {
        boolean on = isOn(K_ON, true);
        boolean left = isOn(K_LEFT, false);
        hudView.setGravity(left ? Gravity.START : Gravity.END);
        if (hudView.getLayoutParams() instanceof FrameLayout.LayoutParams) {
            FrameLayout.LayoutParams lp = (FrameLayout.LayoutParams) hudView.getLayoutParams();
            lp.gravity = Gravity.TOP | (left ? Gravity.START : Gravity.END);
            hudView.setLayoutParams(lp);
        }
        hudView.setVisibility(on ? View.VISIBLE : View.GONE);
        if (on) {
            if (!running) {
                running = true;
                lastFrames = -1;
                handler.removeCallbacks(ticker);
                handler.post(ticker);
            } else {
                updateText();
            }
        } else {
            stop();
        }
    }

    void stop() {
        running = false;
        handler.removeCallbacks(ticker);
    }

    private void updateText() {
        long now = SystemClock.uptimeMillis();
        long curFrames = BbPresent.framesIfLoaded();
        if (lastFrames >= 0 && curFrames >= lastFrames && now > lastTimeMs) {
            long df = curFrames - lastFrames;
            long dt = now - lastTimeMs;
            lastFps = df * 1000.0 / dt;
            lastFrameMs = df > 0 ? (double) dt / df : 0.0;
        }
        lastFrames = curFrames;
        lastTimeMs = now;

        SpannableStringBuilder sb = new SpannableStringBuilder();
        boolean first = true;

        if (isOn(K_FPS, true)) {
            int dotColor = lastFps >= 27.0 ? 0xFF4ADE80 : lastFps >= 20.0 ? 0xFFFACC15 : 0xFFF87171;
            int start = sb.length();
            sb.append("\u25CF ");
            sb.setSpan(new ForegroundColorSpan(dotColor), start, sb.length(), Spanned.SPAN_EXCLUSIVE_EXCLUSIVE);
            sb.append(String.format(Locale.US, "%d fps", Math.round(lastFps)));
            first = false;
        }

        if (isOn(K_MS, true)) {
            if (!first) sb.append('\n');
            sb.append(String.format(Locale.US, "%.1f ms", lastFrameMs));
            first = false;
        }

        if (isOn(K_GPU, true)) {
            int gpuPct = readGpuBusyPct();
            if (gpuPct >= 0) {
                if (!first) sb.append('\n');
                if (lastFrameMs > 0.1) {
                    double gpuMs = lastFrameMs * gpuPct / 100.0;
                    sb.append(String.format(Locale.US, "GPU %.1f ms (%d%%)", gpuMs, gpuPct));
                } else {
                    sb.append(String.format(Locale.US, "GPU %d%%", gpuPct));
                }
                first = false;
            }
        }

        if (isOn(K_CPU, true)) {
            String cpuLine = readCpuClusters();
            if (cpuLine != null && !cpuLine.isEmpty()) {
                if (!first) sb.append('\n');
                sb.append(cpuLine);
                first = false;
            }
        }

        if (isOn(K_TEMP, true)) {
            String tempLine = readTempBattery();
            if (tempLine != null) {
                if (!first) sb.append('\n');
                sb.append(tempLine);
                first = false;
            }
        }

        if (isOn(K_APP_RAM, true)) {
            double appGib = readAppRamGib();
            if (appGib > 0) {
                if (!first) sb.append('\n');
                sb.append(String.format(Locale.US, "App %.2f GiB", appGib));
                first = false;
            }
        }

        if (isOn(K_TOT_RAM, true)) {
            ActivityManager am = (ActivityManager) activity.getSystemService(Context.ACTIVITY_SERVICE);
            if (am != null) {
                ActivityManager.MemoryInfo mi = new ActivityManager.MemoryInfo();
                am.getMemoryInfo(mi);
                double totGib = mi.totalMem / (1024.0 * 1024.0 * 1024.0);
                double usedGib = (mi.totalMem - mi.availMem) / (1024.0 * 1024.0 * 1024.0);
                if (!first) sb.append('\n');
                sb.append(String.format(Locale.US, "RAM %.1f/%.1f GiB", usedGib, totGib));
                first = false;
            }
        }

        if (sb.length() == 0) {
            hudView.setVisibility(View.GONE);
        } else {
            if (isOn(K_ON, true)) hudView.setVisibility(View.VISIBLE);
            hudView.setText(sb);
        }
    }

    private static int readGpuBusyPct() {
        try (BufferedReader br = new BufferedReader(new FileReader("/sys/class/kgsl/kgsl-3d0/gpubusy"))) {
            String line = br.readLine();
            if (line == null) return -1;
            String[] parts = line.trim().split("\\s+");
            if (parts.length >= 2) {
                long busy = Long.parseLong(parts[0]);
                long total = Long.parseLong(parts[1]);
                if (total > 0) return (int) Math.max(0, Math.min(100, (busy * 100L) / total));
            }
        } catch (Throwable ignored) {}
        return -1;
    }

    private static String readCpuClusters() {
        Map<String, List<Double>> clusters = new LinkedHashMap<>();
        for (int cpu = 0; cpu < 8; cpu++) {
            double cur = readCpuFreqGhz("/sys/devices/system/cpu/cpu" + cpu + "/cpufreq/scaling_cur_freq");
            double max = readCpuFreqGhz("/sys/devices/system/cpu/cpu" + cpu + "/cpufreq/cpuinfo_max_freq");
            if (cur <= 0) continue;
            String key = String.format(Locale.US, "%.1f", max > 0 ? max : cur);
            clusters.computeIfAbsent(key, k -> new ArrayList<>()).add(cur);
        }
        if (clusters.isEmpty()) return null;
        StringBuilder sb = new StringBuilder("CPU ");
        boolean first = true;
        for (Map.Entry<String, List<Double>> e : clusters.entrySet()) {
            double avg = 0;
            for (double v : e.getValue()) avg += v;
            avg /= e.getValue().size();
            if (!first) sb.append('\n');
            sb.append(String.format(Locale.US, "%.1f/%s", avg, e.getKey()));
            first = false;
        }
        sb.append(" GHz");
        return sb.toString();
    }

    private static double readCpuFreqGhz(String path) {
        try (BufferedReader br = new BufferedReader(new FileReader(path))) {
            String s = br.readLine();
            if (s != null) return Long.parseLong(s.trim()) / 1_000_000.0;
        } catch (Throwable ignored) {}
        return -1;
    }

    private String readTempBattery() {
        try {
            Intent bi = activity.registerReceiver(null, new IntentFilter(Intent.ACTION_BATTERY_CHANGED));
            if (bi == null) return null;
            int tempTenths = bi.getIntExtra(BatteryManager.EXTRA_TEMPERATURE, -1);
            int level = bi.getIntExtra(BatteryManager.EXTRA_LEVEL, -1);
            int scale = bi.getIntExtra(BatteryManager.EXTRA_SCALE, 100);
            int status = bi.getIntExtra(BatteryManager.EXTRA_STATUS, -1);
            boolean charging = status == BatteryManager.BATTERY_STATUS_CHARGING
                || status == BatteryManager.BATTERY_STATUS_FULL;
            int pct = scale > 0 ? Math.round(level * 100f / scale) : level;
            String t = tempTenths > 0 ? String.format(Locale.US, "%.1f\u00B0C", tempTenths / 10.0) : "";
            String b = pct >= 0 ? pct + "%" : "";
            String bolt = charging ? " \u26A1" : "";
            return (t + " " + b + bolt).trim();
        } catch (Throwable ignored) {}
        return null;
    }

    private double readAppRamGib() {
        int pid = gamePidSupplier != null ? gamePidSupplier.getAsInt() : 0;
        if (pid > 0) {
            try (BufferedReader br = new BufferedReader(new FileReader("/proc/" + pid + "/status"))) {
                String line;
                long rssKb = 0;
                while ((line = br.readLine()) != null) {
                    if (line.startsWith("VmRSS:")) {
                        String[] p = line.trim().split("\\s+");
                        if (p.length >= 2) rssKb = Long.parseLong(p[1]);
                        break;
                    }
                }
                if (rssKb > 0) return rssKb / (1024.0 * 1024.0);
            } catch (Throwable ignored) {}
        }
        try {
            Debug.MemoryInfo mi = new Debug.MemoryInfo();
            Debug.getMemoryInfo(mi);
            return mi.getTotalPss() / (1024.0 * 1024.0);
        } catch (Throwable ignored) {}
        return 0;
    }

    void showDialog() {
        ScrollView scroll = new ScrollView(activity);
        LinearLayout box = new LinearLayout(activity);
        box.setOrientation(LinearLayout.VERTICAL);
        box.setPadding(dp(18), dp(14), dp(18), dp(14));
        box.setBackgroundColor(0xFF14161D);
        scroll.addView(box);

        addHeader(box, "Performance HUD (Live, no restart)");
        addToggle(box, "HUD display", K_ON, true);
        addToggle(box, "Position on top-left (off = top-right)", K_LEFT, false);

        addDivider(box);
        addToggle(box, "FPS", K_FPS, true);
        addToggle(box, "Frametime (ms)", K_MS, true);
        addToggle(box, "GPU usage & time (ms)", K_GPU, true);
        addToggle(box, "CPU clocks (GHz)", K_CPU, true);
        addToggle(box, "Temperature & Battery", K_TEMP, true);
        addToggle(box, "App RAM (GiB)", K_APP_RAM, true);
        addToggle(box, "Total RAM (GiB)", K_TOT_RAM, true);

        if (touchOverlay != null) {
            addDivider(box);
            addHeader(box, "Touch Camera Sensitivity (Live)");
            float curSens = touchOverlay.getCameraSensitivity();
            TextView sensLabel = new TextView(activity);
            sensLabel.setTextColor(0xFFE8DFC9);
            sensLabel.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13);
            sensLabel.setText(String.format(Locale.US, "Swipe sensitivity: %.2fx", curSens));
            sensLabel.setPadding(0, dp(4), 0, dp(4));
            box.addView(sensLabel);

            SeekBar bar = new SeekBar(activity);
            bar.setMax(25); // 0.50x to 3.00x in 0.10 steps
            bar.setProgress(Math.max(0, Math.min(25, Math.round((curSens - 0.5f) * 10f))));
            bar.setOnSeekBarChangeListener(new SeekBar.OnSeekBarChangeListener() {
                @Override public void onProgressChanged(SeekBar s, int p, boolean fromUser) {
                    float val = 0.5f + p * 0.1f;
                    sensLabel.setText(String.format(Locale.US, "Swipe sensitivity: %.2fx", val));
                    touchOverlay.setCameraSensitivity(val);
                }
                @Override public void onStartTrackingTouch(SeekBar s) {}
                @Override public void onStopTrackingTouch(SeekBar s) {}
            });
            box.addView(bar);
        }

        new AlertDialog.Builder(activity)
            .setTitle("Performance HUD & Camera")
            .setView(scroll)
            .setPositiveButton("Close", null)
            .show();
    }

    private void addHeader(LinearLayout box, String title) {
        TextView tv = new TextView(activity);
        tv.setText(title);
        tv.setTextColor(0xFFC6AD76);
        tv.setTypeface(Typeface.DEFAULT_BOLD);
        tv.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13);
        tv.setPadding(0, dp(6), 0, dp(6));
        box.addView(tv);
    }

    private void addDivider(LinearLayout box) {
        View v = new View(activity);
        v.setBackgroundColor(0x33C6AD76);
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
            LinearLayout.LayoutParams.MATCH_PARENT, dp(1));
        lp.setMargins(0, dp(8), 0, dp(8));
        box.addView(v, lp);
    }

    private void addToggle(LinearLayout box, String label, String key, boolean defVal) {
        Switch sw = new Switch(activity);
        sw.setText(label);
        sw.setTextColor(0xFFE8DFC9);
        sw.setTextSize(TypedValue.COMPLEX_UNIT_SP, 14);
        sw.setChecked(isOn(key, defVal));
        sw.setPadding(0, dp(6), 0, dp(6));
        sw.setOnCheckedChangeListener((btn, checked) -> {
            prefs.edit().putBoolean(key, checked).apply();
            applyLive();
        });
        box.addView(sw);
    }
}
