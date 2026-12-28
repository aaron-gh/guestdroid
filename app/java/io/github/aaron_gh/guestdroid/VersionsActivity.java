package io.github.aaron_gh.guestdroid;

import android.app.Activity;
import android.app.AlertDialog;
import android.os.Bundle;
import android.text.format.Formatter;
import android.view.View;
import android.view.ViewGroup;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.ProgressBar;
import android.widget.ScrollView;
import android.widget.TextView;

import java.io.File;
import java.io.IOException;
import java.util.ArrayList;
import java.util.List;
import java.util.Properties;

/** Android versions: Google's arm64 system images, installed or available. */
public class VersionsActivity extends Activity implements InstallService.Listener {
    private LinearLayout list;
    private TextView status;
    private ProgressBar bar;
    private Button cancel;
    private List<Catalog.Release> releases = new ArrayList<>();

    @Override
    protected void onCreate(Bundle saved) {
        super.onCreate(saved);
        setTitle(R.string.versions);
        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        int pad = (int) (16 * getResources().getDisplayMetrics().density);
        root.setPadding(pad, pad, pad, pad);

        status = new TextView(this);
        status.setAccessibilityLiveRegion(View.ACCESSIBILITY_LIVE_REGION_POLITE);
        root.addView(status);
        bar = new ProgressBar(this, null, android.R.attr.progressBarStyleHorizontal);
        bar.setMax(1000);
        bar.setVisibility(View.GONE);
        root.addView(bar);
        cancel = new Button(this);
        cancel.setText(R.string.cancel_install);
        cancel.setVisibility(View.GONE);
        cancel.setOnClickListener(v -> startService(new android.content.Intent(this, InstallService.class)
                .setAction(InstallService.ACTION_CANCEL)));
        root.addView(cancel);

        TextView free = new TextView(this);
        free.setText(getString(R.string.free_storage,
                Formatter.formatShortFileSize(this, getFilesDir().getUsableSpace())));
        root.addView(free);

        ScrollView scroll = new ScrollView(this);
        list = new LinearLayout(this);
        list.setOrientation(LinearLayout.VERTICAL);
        scroll.addView(list);
        root.addView(scroll, new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, 0, 1));
        setContentView(root);

        if (!InstallService.running()) {
            File home = GuestService.guestHome(this);
            new Thread(() -> Installer.removeLeftovers(home), "Leftovers").start();
        }
        status.setText(R.string.versions_loading);
        new Thread(() -> {
            List<Catalog.Release> r;
            String error = null;
            try {
                r = Catalog.load(getCacheDir());
            } catch (IOException e) {
                r = new ArrayList<>();
                error = e.getMessage();
            }
            final List<Catalog.Release> loaded = r;
            final String err = error;
            runOnUiThread(() -> {
                releases = loaded;
                if (err != null) status.setText(getString(R.string.versions_offline, err));
                else if (!InstallService.running()) status.setText("");
                refresh();
            });
        }, "Catalog").start();
    }

    @Override
    protected void onStart() {
        super.onStart();
        InstallService.addListener(this);
    }

    @Override
    protected void onStop() {
        InstallService.removeListener(this);
        super.onStop();
    }

    @Override
    public void onInstallProgress(String text, int permille, boolean running) {
        // The status line (a live region) changes only with the step: percentages and sizes stay
        // on the progress bar, so screen readers announce each step once.
        String step = text.replaceAll(", \\d+ percent[^\n]*", "");
        if (!step.isEmpty() && !step.contentEquals(status.getText())) {
            status.setText(step);
            bar.setContentDescription(step);
        }
        bar.setVisibility(running ? View.VISIBLE : View.GONE);
        bar.setProgress(permille);
        cancel.setVisibility(running ? View.VISIBLE : View.GONE);
        if (!running) refresh();
    }

    private void refresh() {
        list.removeAllViews();
        File home = GuestService.guestHome(this);
        String selected = Guests.selected(this);
        List<String> shown = new ArrayList<>();
        // Installed versions first, then the rest of Google's list.
        String[] dirs = Installer.versionsDir(home).list();
        if (dirs != null) {
            for (String id : dirs) {
                if (!Installer.installed(home, id)) continue;
                Properties p = Installer.info(home, id);
                String label = p.getProperty("description", id) + ", " + getString(R.string.installed)
                        + (id.equals(selected) ? ", " + getString(R.string.in_use) : "");
                addRow(label, v -> installedActions(id, p.getProperty("description", id)));
                shown.add(id);
            }
        }
        // One row per version; its images (AOSP, Google APIs, Google Play) are chosen on install.
        java.util.LinkedHashMap<String, List<Catalog.Release>> byLevel = new java.util.LinkedHashMap<>();
        for (Catalog.Release r : releases) {
            if (shown.contains(r.id())) continue;
            byLevel.computeIfAbsent(r.apiLevel, k -> new ArrayList<>()).add(r);
        }
        for (List<Catalog.Release> images : byLevel.values()) {
            Catalog.Release first = images.get(0);
            String name = Versions.name(first.apiLevel) + " (API " + first.apiLevel + ")";
            String label = images.size() == 1
                    ? first.describe() + ", " + Formatter.formatShortFileSize(this, first.size)
                    : getString(R.string.version_images, name, images.size());
            addRow(label, v -> {
                if (images.size() == 1) confirmInstall(first);
                else chooseImage(name, images);
            });
        }
    }

    private void chooseImage(String name, List<Catalog.Release> images) {
        String[] items = new String[images.size()];
        for (int i = 0; i < items.length; i++) {
            Catalog.Release r = images.get(i);
            int what = "google_apis".equals(r.tag) ? R.string.image_google_apis
                    : "google_apis_playstore".equals(r.tag) ? R.string.image_playstore : R.string.image_aosp;
            items[i] = getString(what) + ", " + Formatter.formatShortFileSize(this, r.size);
        }
        new AlertDialog.Builder(this)
                .setTitle(getString(R.string.image_title, name))
                .setItems(items, (d, which) -> confirmInstall(images.get(which)))
                .setNegativeButton(R.string.cancel, null)
                .show();
    }

    private void addRow(String label, View.OnClickListener click) {
        Button b = new Button(this);
        b.setText(label);
        b.setAllCaps(false);
        b.setOnClickListener(click);
        list.addView(b, new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT));
    }

    private void installedActions(String id, String description) {
        String[] items = { getString(R.string.use_version), getString(R.string.delete_version) };
        new AlertDialog.Builder(this)
                .setTitle(description)
                .setItems(items, (d, which) -> {
                    if (which == 0) {
                        Guests.select(this, id);
                        status.setText(getString(R.string.version_chosen, description));
                        refresh();
                    } else {
                        confirmDelete(id, description);
                    }
                })
                .show();
    }

    private void confirmDelete(String id, String description) {
        if (id.equals(Guests.selected(this)) && (GuestService.state() == GuestService.State.RUNNING || GuestService.state() == GuestService.State.STARTING)) {
            status.setText(R.string.stop_before_delete);
            return;
        }
        new AlertDialog.Builder(this)
                .setTitle(getString(R.string.delete_title, description))
                .setMessage(R.string.delete_message)
                .setNegativeButton(R.string.cancel, null)
                .setPositiveButton(R.string.delete_version, (d, w) -> {
                    status.setText(getString(R.string.deleting, description));
                    new Thread(() -> {
                        Files.delete(Installer.versionDir(GuestService.guestHome(this), id));
                        if (id.equals(Guests.selected(this))) Guests.select(this, null);
                        runOnUiThread(() -> {
                            status.setText(getString(R.string.deleted, description));
                            refresh();
                        });
                    }).start();
                })
                .show();
    }

    private void confirmInstall(Catalog.Release r) {
        if (InstallService.running()) {
            status.setText(R.string.install_busy);
            return;
        }
        Catalog.Release renderer = Renderer.needed(r.api) ? Renderer.source(releases) : null;
        askLicence(r, r, renderer);
    }

    /** Shows the licence of {@code l} (the version, then its renderer's) unless accepted, then installs. */
    private void askLicence(Catalog.Release l, Catalog.Release r, Catalog.Release renderer) {
        if (l == null) {
            InstallService.start(this, r, renderer);
            return;
        }
        final Catalog.Release next = l == r ? renderer : null;
        if (l.licenceText != null && !Guests.licenceAccepted(this, l.licenceText)) {
            TextView t = new TextView(this);
            t.setText(l.licenceText);
            t.setTextIsSelectable(true);
            int pad = (int) (16 * getResources().getDisplayMetrics().density);
            t.setPadding(pad, pad, pad, pad);
            ScrollView sv = new ScrollView(this);
            sv.addView(t);
            new AlertDialog.Builder(this)
                    .setTitle(getString(R.string.licence_title, l.describe()))
                    .setView(sv)
                    .setNegativeButton(R.string.decline, (d, w) -> status.setText(R.string.licence_declined))
                    .setOnCancelListener(d -> status.setText(R.string.licence_declined))
                    .setPositiveButton(R.string.accept, (d, w) -> {
                        Guests.acceptLicence(this, l.licenceText);
                        askLicence(next, r, renderer);
                    })
                    .show();
            return;
        }
        askLicence(next, r, renderer);
    }
}
