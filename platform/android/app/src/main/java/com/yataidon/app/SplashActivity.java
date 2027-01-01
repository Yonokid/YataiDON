package com.yataidon.app;

import android.app.Activity;
import android.content.Context;
import android.content.Intent;
import android.content.SharedPreferences;
import android.content.res.AssetManager;
import android.graphics.Color;
import android.net.Uri;
import android.os.Bundle;
import android.os.Environment;
import android.provider.DocumentsContract;
import android.provider.Settings;
import android.util.Log;
import android.view.Gravity;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.TextView;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;

// Real launcher entry point (see AndroidManifest.xml). Extracts the bundled
// Songs (skins are downloaded by the onboarding screen) (android/app/build.gradle's copyGameDataAssets task, mirroring
// the iOS GameData bundle -- see cmake/ios_assets.cmake) to dataDir()
// on a background thread, then starts YataiDONActivity/SDL_main.
//
// This has to be a separate plain Activity, not part of YataiDONActivity's
// onCreate(): extraction of a first install's ~1.5GB blocked the calling
// thread long enough that the system's activity-pause/stop watchdog fired
// and froze the process before it ever finished (observed on-device). A
// background thread here keeps onCreate() itself fast, so the normal
// activity lifecycle isn't affected while extraction runs behind it.
public class SplashActivity extends Activity {
    private static final String SHARED_DIR = "/sdcard/YataiDON";
    private static final String USE_APP_DIR = "use_app_dir";

    private boolean started;

    // Needs no permission. GameDataProvider shows it in the system Files app.
    static File appDir(Context context) {
        File dir = context.getExternalFilesDir(null);
        return dir != null ? dir : context.getFilesDir();
    }

    static File dataDir(Context context) {
        return Environment.isExternalStorageManager() ? new File(SHARED_DIR) : appDir(context);
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        LinearLayout layout = new LinearLayout(this);
        layout.setOrientation(LinearLayout.VERTICAL);
        layout.setGravity(Gravity.CENTER);
        layout.setBackgroundColor(Color.BLACK);
        setContentView(layout);
        if (canStart()) return;

        TextView message = new TextView(this);
        message.setTextColor(Color.WHITE);
        message.setGravity(Gravity.CENTER);
        message.setText("Where should YataiDON keep its songs, skins, scores and settings?\n\n"
                + "App folder: no permission needed. Open it from the Files app. Uninstalling YataiDON deletes it.\n"
                + SHARED_DIR + ": needs access to all files. Uninstalling YataiDON keeps it.\n");
        layout.addView(message);
        addButton(layout, "Use the app folder", () -> {
            prefs().edit().putBoolean(USE_APP_DIR, true).apply();
            start();
        });
        addButton(layout, "Use " + SHARED_DIR, this::requestStorageAccess);
    }

    private void addButton(LinearLayout layout, String label, Runnable action) {
        Button button = new Button(this);
        button.setText(label);
        button.setAllCaps(false);
        button.setOnClickListener(v -> action.run());
        layout.addView(button, new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.WRAP_CONTENT, LinearLayout.LayoutParams.WRAP_CONTENT));
    }

    private SharedPreferences prefs() {
        return getSharedPreferences("storage", MODE_PRIVATE);
    }

    private boolean canStart() {
        return Environment.isExternalStorageManager() || prefs().getBoolean(USE_APP_DIR, false);
    }

    @Override
    protected void onResume() {
        super.onResume();
        if (canStart()) start();
    }

    private void start() {
        if (started) return;
        started = true;
        setContentView(new LinearLayout(this));
        new Thread(() -> {
            extractAssetDir(getAssets(), "Songs", new File(dataDir(this), "Songs"));
            getContentResolver().notifyChange(
                    DocumentsContract.buildRootsUri(getPackageName() + ".documents"), null);
            runOnUiThread(this::launchGame);
        }, "GameDataExtract").start();
    }

    private void requestStorageAccess() {
        startActivity(new Intent(Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION,
                Uri.parse("package:" + getPackageName())));
    }

    private void launchGame() {
        startActivity(new Intent(this, YataiDONActivity.class));
        finish();
    }

    // Skips files that already exist so later app updates don't clobber
    // the user's own Songs.
    private void extractAssetDir(AssetManager assets, String assetPath, File destDir) {
        String[] children;
        try {
            children = assets.list(assetPath);
        } catch (IOException e) {
            Log.e("YataiDON", "Failed to list assets at " + assetPath, e);
            return;
        }
        if (children == null || children.length == 0) return;
        destDir.mkdirs();
        for (String child : children) {
            String childAssetPath = assetPath + "/" + child;
            File childDest = new File(destDir, child);
            String[] grandchildren;
            try {
                grandchildren = assets.list(childAssetPath);
            } catch (IOException e) {
                grandchildren = null;
            }
            if (grandchildren != null && grandchildren.length > 0) {
                extractAssetDir(assets, childAssetPath, childDest);
            } else if (!childDest.exists()) {
                extractAssetFile(assets, childAssetPath, childDest);
            }
        }
    }

    private void extractAssetFile(AssetManager assets, String assetPath, File dest) {
        File part = new File(dest.getPath() + ".part");
        try (InputStream in = assets.open(assetPath);
             OutputStream out = new FileOutputStream(part)) {
            byte[] buf = new byte[64 * 1024];
            int n;
            while ((n = in.read(buf)) > 0) out.write(buf, 0, n);
        } catch (IOException e) {
            Log.e("YataiDON", "Failed to extract asset " + assetPath, e);
            part.delete();
            return;
        }
        if (!part.renameTo(dest)) Log.e("YataiDON", "Failed to rename " + part);
    }
}
