package com.ducvd89.bloodborne;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.Context;
import android.content.SharedPreferences;
import android.graphics.Color;
import android.graphics.Typeface;
import android.graphics.drawable.GradientDrawable;
import android.view.Gravity;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.Switch;
import android.widget.TextView;
import java.io.File;
import java.io.FileOutputStream;
import java.nio.charset.StandardCharsets;
import java.util.LinkedHashMap;
import java.util.Map;

public final class SekiroOptionsDialog {
    private static final String PREFS = "sekiro_engine_opts";
    private static final String FILE_NAME = "sekiro_live_opts.ini";

    private static final String[] KEYS = {
        "sfx_off", "dyn", "sun", "lshad", "above", "ssao", "ssr", "scat",
        "mb", "aa", "env", "wet", "wrip", "wphys", "sss", "lens"
    };

    private static boolean defaultFor(String key) {
        return "sfx_off".equals(key) || "dyn".equals(key);
    }

    public static void syncSavedToFile(Context ctx, File baseDir) {
        SharedPreferences sp = ctx.getSharedPreferences(PREFS, Context.MODE_PRIVATE);
        StringBuilder sb = new StringBuilder();
        for (String k : KEYS) {
            boolean v = sp.getBoolean(k, defaultFor(k));
            sb.append(k).append('=').append(v ? '1' : '0').append('\n');
        }
        try {
            if (!baseDir.exists()) baseDir.mkdirs();
            File out = new File(baseDir, FILE_NAME);
            try (FileOutputStream fos = new FileOutputStream(out)) {
                fos.write(sb.toString().getBytes(StandardCharsets.UTF_8));
            }
        } catch (Throwable ignored) {}
    }

    public static void show(Activity activity, File baseDir) {
        final SharedPreferences sp = activity.getSharedPreferences(PREFS, Context.MODE_PRIVATE);
        final float d = activity.getResources().getDisplayMetrics().density;
        final int pad = Math.round(14 * d);

        ScrollView scroll = new ScrollView(activity);
        LinearLayout root = new LinearLayout(activity);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setPadding(pad, pad, pad, pad);
        root.setBackgroundColor(0xFF14161B);
        scroll.addView(root);

        TextView subtitle = new TextView(activity);
        subtitle.setText("Applies live in under 1 second with no restart required.");
        subtitle.setTextColor(0xFF9AA3B2);
        subtitle.setTextSize(12f);
        subtitle.setPadding(0, 0, 0, Math.round(10 * d));
        root.addView(subtitle);

        // 1-Tap Chip Presets
        TextView pTitle = new TextView(activity);
        pTitle.setText("CHIP PRESETS");
        pTitle.setTextColor(0xFFE0B86A);
        pTitle.setTypeface(Typeface.DEFAULT_BOLD);
        pTitle.setTextSize(11f);
        pTitle.setPadding(0, 0, 0, Math.round(6 * d));
        root.addView(pTitle);

        LinearLayout presetRow = new LinearLayout(activity);
        presetRow.setOrientation(LinearLayout.HORIZONTAL);
        root.addView(presetRow);

        final Map<String, Switch> switches = new LinkedHashMap<>();

        Runnable writeNow = () -> syncSavedToFile(activity, baseDir);

        java.util.function.BiConsumer<String, Runnable> addPreset = (label, action) -> {
            Button b = new Button(activity);
            b.setText(label);
            b.setAllCaps(false);
            b.setTextColor(Color.WHITE);
            b.setTextSize(11f);
            GradientDrawable bg = new GradientDrawable();
            bg.setColor(0xFF252A34);
            bg.setCornerRadius(8 * d);
            bg.setStroke(Math.round(1 * d), 0xFF3A4252);
            b.setBackground(bg);
            LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f);
            lp.setMargins(Math.round(3 * d), 0, Math.round(3 * d), Math.round(10 * d));
            b.setLayoutParams(lp);
            b.setOnClickListener(v -> {
                action.run();
                writeNow.run();
            });
            presetRow.addView(b);
        };

        java.util.function.Consumer> applyMap = vals -> {
            SharedPreferences.Editor ed = sp.edit();
            for (String k : KEYS) {
                boolean v = vals.containsKey(k) ? Boolean.TRUE.equals(vals.get(k)) : false;
                ed.putBoolean(k, v);
                Switch sw = switches.get(k);
                if (sw != null) sw.setChecked(v);
            }
            ed.apply();
        };

        addPreset.accept("Ultra (7G3)", () -> {
            Map<String, Boolean> m = new LinkedHashMap<>();
            m.put("sfx_off", true);
            applyMap.accept(m);
        });
        addPreset.accept("Balanced (F7)", () -> {
            Map<String, Boolean> m = new LinkedHashMap<>();
            m.put("sfx_off", true);
            m.put("dyn", true);
            applyMap.accept(m);
        });
        addPreset.accept("High Visuals", () -> {
            Map<String, Boolean> m = new LinkedHashMap<>();
            m.put("sfx_off", false);
            m.put("dyn", true);
            m.put("sun", true);
            m.put("ssao", true);
            m.put("wet", true);
            m.put("env", true);
            applyMap.accept(m);
        });

        TextView tTitle = new TextView(activity);
        tTitle.setText("NATIVE ENGINE SWITCHES");
        tTitle.setTextColor(0xFFE0B86A);
        tTitle.setTypeface(Typeface.DEFAULT_BOLD);
        tTitle.setTextSize(11f);
        tTitle.setPadding(0, Math.round(6 * d), 0, Math.round(4 * d));
        root.addView(tTitle);

        String[][] items = {
            {"sfx_off", "Disable Map SFX & Snow (SFX-OFF)"},
            {"dyn",     "Dynamic Lights"},
            {"sun",     "Sun Shadows (Directional)"},
            {"lshad",   "Light Shadows"},
            {"above",   "Above Shadow"},
            {"ssao",    "SSAO (Ambient Occlusion)"},
            {"ssr",     "SSR (Screen-Space Reflections)"},
            {"scat",    "Volumetric Light Scatter / Fog"},
            {"mb",      "Motion Blur"},
            {"aa",      "Anti-Aliasing (AA)"},
            {"env",     "Environment Reflections"},
            {"wet",     "Wet Surfaces"},
            {"wrip",    "Water Ripples"},
            {"wphys",   "Water Physics"},
            {"sss",     "Skin Subsurface Scattering"},
            {"lens",    "Lens Simulation"}
        };

        for (String[] item : items) {
            final String key = item[0];
            LinearLayout row = new LinearLayout(activity);
            row.setOrientation(LinearLayout.HORIZONTAL);
            row.setGravity(Gravity.CENTER_VERTICAL);
            row.setPadding(0, Math.round(5 * d), 0, Math.round(5 * d));

            TextView tv = new TextView(activity);
            tv.setText(item[1]);
            tv.setTextColor(0xFFE6EAF2);
            tv.setTextSize(13f);
            tv.setLayoutParams(new LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f));
            row.addView(tv);

            Switch sw = new Switch(activity);
            sw.setChecked(sp.getBoolean(key, defaultFor(key)));
            sw.setOnCheckedChangeListener((btn, checked) -> {
                sp.edit().putBoolean(key, checked).apply();
                writeNow.run();
            });
            switches.put(key, sw);
            row.addView(sw);
            root.addView(row);
        }

        new AlertDialog.Builder(activity)
            .setTitle("Sekiro Engine Options (Live)")
            .setView(scroll)
            .setPositiveButton("Done", null)
            .show();
    }
}
