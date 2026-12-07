package lab.iosnative;

import android.app.Activity;
import android.content.Intent;
import android.graphics.Color;
import android.graphics.Typeface;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.view.Gravity;
import android.view.ViewGroup;
import android.widget.Button;
import android.widget.HorizontalScrollView;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;
import java.util.zip.ZipEntry;
import java.util.zip.ZipInputStream;

/** Runs an unencrypted arm64 iOS executable (bundled example, picked Mach-O or .ipa) natively, in-process. */
public class MainActivity extends Activity implements SwiftUIView.Host {
    static { System.loadLibrary("iosnative"); }
    static native int nativeRun(byte[] macho, String name, String sandboxRoot, String sysroot, String bundleDir, String[] args);
    static native byte[] nativePoll();
    static native int nativeSymbolCount();

    private static final int PICK = 1;
    private TextView console;
    private ScrollView scroll;
    private final Handler ui = new Handler(Looper.getMainLooper());
    private volatile boolean running;
    private final StringBuilder text = new StringBuilder();
    private LinearLayout consoleRoot;
    private boolean swiftuiShown;

    @Override protected void onCreate(Bundle b) {
        super.onCreate(b);
        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setBackgroundColor(Color.rgb(16, 18, 22));
        root.setPadding(24, 140, 24, 24);   // below the status bar (edge-to-edge since Android 15)

        TextView title = new TextView(this);
        title.setText("iOS Native Lab");
        title.setTextColor(Color.WHITE); title.setTextSize(22); title.setTypeface(Typeface.DEFAULT_BOLD);
        root.addView(title);
        TextView sub = new TextView(this);
        sub.setText("Mach-O arm64 do iOS rodando direto na CPU deste aparelho (" + Build.SUPPORTED_ABIS[0] + ", Android "
                + Build.VERSION.RELEASE + "). libSystem: " + nativeSymbolCount() + " símbolos sobre a bionic.");
        sub.setTextColor(Color.rgb(160, 170, 185)); sub.setTextSize(13);
        root.addView(sub);

        LinearLayout row = new LinearLayout(this);
        row.setOrientation(LinearLayout.HORIZONTAL);
        HorizontalScrollView hs = new HorizontalScrollView(this);
        hs.addView(row);
        root.addView(hs);
        try {
            for (String g : getAssets().list("guests")) row.addView(button(g, () -> runAsset(g)));
        } catch (IOException e) { append("[ui] " + e + "\n"); }
        row.addView(button("Abrir .ipa / .app.zip / Mach-O…", this::pick));
        row.addView(button("Limpar", () -> { text.setLength(0); console.setText(""); }));

        scroll = new ScrollView(this);
        console = new TextView(this);
        console.setTypeface(Typeface.MONOSPACE); console.setTextSize(11);
        console.setTextColor(Color.rgb(210, 235, 210)); console.setTextIsSelectable(true);
        scroll.addView(console);
        root.addView(scroll, new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, 0, 1));
        setContentView(root);
        consoleRoot = root;
        SwiftUIView.host = this;
        SwiftUIView.context = this;
        append("Escolha um exemplo embutido ou abra um .ipa, um .zip de um .app (aparelho ou simulador arm64) ou um Mach-O (build de desenvolvimento, não criptografado).\n");
        poll();
        // development hook: adb push a file to the app's external files dir, then
        //   am start -n lab.iosnative/.MainActivity -e run <file name> [-e args "<launch arguments, space-separated>"]
        String run = getIntent().getStringExtra("run");
        String extra = getIntent().getStringExtra("args");
        launchArgs = extra == null || extra.trim().isEmpty() ? new String[0] : extra.trim().split("\\s+");
        if (run != null) openFile(new File(getExternalFilesDir(null), run));
    }

    private void openFile(File f) {
        try (InputStream in = new java.io.FileInputStream(f)) { openBytes(f.getName(), readAll(in)); }
        catch (Exception e) { append("[ui] não consegui ler " + f + ": " + e + "\n"); }
    }

    private void openBytes(String name, byte[] bytes) throws IOException {
        if (bytes.length > 4 && bytes[0] == 'P' && bytes[1] == 'K') {
            File bundles = new File(getFilesDir(), "bundles");
            deleteTree(bundles);
            Ipa.Result r = Ipa.extract(bytes, bundles);
            append("\n[ipa] " + r.summary + "\n");
            if (r.executable != null) start(r.executableName, r.executable, r.appDir);
        } else start(name, bytes, null);
    }

    private Button button(String label, Runnable r) {
        Button bt = new Button(this);
        bt.setText(label); bt.setAllCaps(false); bt.setGravity(Gravity.CENTER);
        bt.setOnClickListener(v -> r.run());
        return bt;
    }

    private void append(String s) {
        if (Looper.myLooper() != Looper.getMainLooper()) { ui.post(() -> append(s)); return; }
        text.append(s);
        if (text.length() > 200_000) text.delete(0, text.length() - 150_000);
        console.setText(text);
        scroll.post(() -> scroll.fullScroll(ScrollView.FOCUS_DOWN));
    }

    private void poll() {
        byte[] b = nativePoll();
        if (b.length > 0) append(new String(b, StandardCharsets.UTF_8));
        ui.postDelayed(this::poll, 100);
    }

    // the guest's "/": the runtime lays out the app's container in it (/private/var/..., /var and /tmp links)
    private File sandbox() {
        File r = new File(getFilesDir(), "root");
        r.mkdirs();
        return r;
    }

    static void deleteTree(File f) {
        File[] kids = f.listFiles();
        if (kids != null && !isLink(f)) for (File k : kids) deleteTree(k);
        f.delete();
    }
    static boolean isLink(File f) { return java.nio.file.Files.isSymbolicLink(f.toPath()); }

    // The open runtime's dylibs (libobjc, libc++abi, libunwind, libsystem_blocks: built from source by the
    // ios-browser-lab) ship as assets under sysroot/ and are copied to files/sysroot at their install paths.
    // copied once per installed version of this app (about 105 MB: the Swift runtime, CoreFoundation, Foundation, ICU)
    private File sysroot() throws IOException {
        File r = new File(getFilesDir(), "sysroot");
        long stamp;
        try { stamp = getPackageManager().getPackageInfo(getPackageName(), 0).lastUpdateTime; }
        catch (Exception e) { stamp = -1; }
        File mark = new File(getFilesDir(), "sysroot.stamp");
        String want = Long.toString(stamp);
        if (stamp != -1 && mark.exists() && want.equals(new String(java.nio.file.Files.readAllBytes(mark.toPath()), StandardCharsets.UTF_8))) return r;
        append("[ui] copiando o sistema (uma vez por instalação)...\n");
        deleteTree(r);
        copyAssetTree("sysroot", r);
        java.nio.file.Files.write(mark.toPath(), want.getBytes(StandardCharsets.UTF_8));
        return r;
    }

    private void copyAssetTree(String asset, File to) throws IOException {
        String[] kids = getAssets().list(asset);
        if (kids == null || kids.length == 0) {   // a file
            to.getParentFile().mkdirs();
            try (InputStream in = getAssets().open(asset); java.io.FileOutputStream out = new java.io.FileOutputStream(to)) {
                byte[] b = new byte[65536]; for (int n; (n = in.read(b)) > 0;) out.write(b, 0, n);
            }
            return;
        }
        for (String k : kids) copyAssetTree(asset + "/" + k, new File(to, k));
    }

    /** The user's languages and region, as an iOS device's settings reach an app: the launch arguments
     *  -AppleLanguages ("pt-BR", "en-US") -AppleLocale pt_BR (the ios-browser-lab's way; it defaults to en_US without them). */
    private static String[] concat(String[] a, String[] b) {
        String[] r = java.util.Arrays.copyOf(a, a.length + b.length);
        System.arraycopy(b, 0, r, a.length, b.length);
        return r;
    }

    static String[] languageArgs() {
        android.os.LocaleList ll = android.os.LocaleList.getDefault();
        StringBuilder langs = new StringBuilder("(");
        for (int i = 0; i < ll.size(); i++) {
            java.util.Locale l = ll.get(i);
            String tag = l.getLanguage() + (l.getScript().isEmpty() ? "" : "-" + l.getScript()) + (l.getCountry().isEmpty() ? "" : "-" + l.getCountry());
            langs.append(i == 0 ? "" : ", ").append('"').append(tag).append('"');
        }
        langs.append(")");
        java.util.Locale d = ll.size() > 0 ? ll.get(0) : java.util.Locale.US;
        String locale = d.getLanguage() + (d.getCountry().isEmpty() ? "" : "_" + d.getCountry());
        return new String[] { "-AppleLanguages", langs.toString(), "-AppleLocale", locale };
    }

    private String[] launchArgs = new String[0];   // the development hook's launch arguments, after the language ones

    private void start(String name, byte[] macho, File bundleDir) {
        if (running) { append("[ui] já há um app rodando\n"); return; }
        running = true;
        SwiftUIView.reset();
        append("\n");
        new Thread(() -> {
            // the keychain is kept outside the app's container, as a device keeps it (native/libsystem_more.c)
            try { android.system.Os.setenv("IOSRUN_KEYCHAIN", new File(getFilesDir(), "keychain.bin").getAbsolutePath(), true); } catch (Exception e) { }
            try { nativeRun(macho, name, sandbox().getAbsolutePath(), sysroot().getAbsolutePath(), bundleDir == null ? null : bundleDir.getAbsolutePath(), concat(languageArgs(), launchArgs)); }
            catch (Throwable e) { append("[ui] " + e + "\n"); }
            finally { running = false; ui.post(this::showConsole); }
        }, "ios-guest-launcher").start();
    }

    // SwiftUIView.Host: the app's screen replaces the console until the app exits (Back quits it)
    @Override public void showSwiftUI(SwiftUIView v) {
        ui.post(() -> {
            swiftuiShown = true;
            setContentView(v);
            // the keyboard covers the app as on iOS, without resizing its screen (the app is not told the keyboard's height yet)
            getWindow().setSoftInputMode(android.view.WindowManager.LayoutParams.SOFT_INPUT_ADJUST_NOTHING);
            if (!v.dark()) getWindow().getDecorView().setSystemUiVisibility(
                    android.view.View.SYSTEM_UI_FLAG_LIGHT_STATUS_BAR | android.view.View.SYSTEM_UI_FLAG_LIGHT_NAVIGATION_BAR);
        });
    }
    @Override public void log(String s) { append(s); }
    private void showConsole() {
        if (!swiftuiShown) return;
        swiftuiShown = false;
        getWindow().getDecorView().setSystemUiVisibility(0);
        setContentView(consoleRoot);
    }
    @Override public void onBackPressed() {
        if (swiftuiShown && running) { append("[ui] fechando o app SwiftUI\n"); SwiftUIView.close(); return; }
        super.onBackPressed();
    }

    private void runAsset(String name) {
        try (InputStream in = getAssets().open("guests/" + name)) { start(name, readAll(in), null); }
        catch (IOException e) { append("[ui] " + e + "\n"); }
    }

    private void pick() {
        Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT);
        i.addCategory(Intent.CATEGORY_OPENABLE);
        i.setType("*/*");
        startActivityForResult(i, PICK);
    }

    @Override protected void onActivityResult(int req, int res, Intent data) {
        super.onActivityResult(req, res, data);
        if (req != PICK || res != RESULT_OK || data == null) return;
        Uri uri = data.getData();
        try (InputStream in = getContentResolver().openInputStream(uri)) {
            String name = uri.getLastPathSegment() == null ? "app" : new File(uri.getLastPathSegment()).getName();
            openBytes(name, readAll(in));
        } catch (Exception e) { append("[ui] não consegui ler o arquivo: " + e + "\n"); }
    }

    static byte[] readAll(InputStream in) throws IOException {
        ByteArrayOutputStream o = new ByteArrayOutputStream();
        byte[] buf = new byte[1 << 16]; int n;
        while ((n = in.read(buf)) > 0) o.write(buf, 0, n);
        return o.toByteArray();
    }

    /** .ipa = zip with Payload/<Name>.app/; also a zip of the .app folder itself (as the Finder or `zip -r` makes it,
     *  at any depth: the iOS Simulator has no .ipa, its build is the folder). The bundle is the first <Name>.app/ in the
     *  archive (one app per archive; macOS's __MACOSX/ entries are skipped); the executable is named by Info.plist's
     *  CFBundleExecutable. The whole bundle is written under {@code into}, and the runtime copies it into the app's
     *  container. */
    static final class Ipa {
        static final class Result { String summary; String executableName; byte[] executable; File appDir; }

        static Result extract(byte[] zip, File into) throws IOException {
            Result r = new Result();
            String appDir = null, prefix = null; byte[] plist = null;
            java.util.Map<String, byte[]> top = new java.util.HashMap<>();
            String base = into.getCanonicalPath() + File.separator;
            try (ZipInputStream z = new ZipInputStream(new java.io.ByteArrayInputStream(zip))) {
                ZipEntry e;
                while ((e = z.getNextEntry()) != null) {
                    String n = e.getName();
                    if (e.isDirectory() || n.startsWith("__MACOSX/")) continue;
                    if (prefix == null) {
                        int at = n.indexOf(".app/");
                        if (at < 0) continue;
                        prefix = n.substring(0, at + 5);
                        appDir = n.substring(n.lastIndexOf('/', at) + 1, at + 4);
                    }
                    if (!n.startsWith(prefix)) continue;                                       // one app per archive
                    String inApp = n.substring(prefix.length());
                    File out = new File(new File(into, appDir), inApp);
                    if (!out.getCanonicalPath().startsWith(base)) continue;                    // no entry may leave the folder
                    byte[] data = readAll(z);
                    out.getParentFile().mkdirs();
                    java.nio.file.Files.write(out.toPath(), data);
                    if (inApp.equals("Info.plist")) plist = data; else if (!inApp.contains("/")) top.put(inApp, data);
                }
            }
            if (appDir == null) { r.summary = "nenhum <Nome>.app no arquivo (um .ipa ou um .zip da pasta .app)"; return r; }
            String exe = plist != null ? Plist.string(plist, "CFBundleExecutable") : null;
            String bundleId = plist != null ? Plist.string(plist, "CFBundleIdentifier") : null;
            if (exe == null) exe = appDir.substring(0, appDir.length() - 4);
            r.executableName = exe;
            r.executable = top.get(exe);
            r.appDir = new File(into, appDir);
            r.summary = appDir + " (" + (bundleId != null ? bundleId : "sem bundle id") + "), executável " + exe
                    + (r.executable == null ? " NÃO encontrado" : ", " + r.executable.length + " bytes");
            return r;
        }
    }

    /** Minimal property-list reader: top-level dictionary string values, binary (bplist00) or XML. */
    static final class Plist {
        static String string(byte[] b, String key) {
            if (b.length > 8 && new String(b, 0, 8, StandardCharsets.US_ASCII).equals("bplist00")) return binary(b, key);
            String s = new String(b, StandardCharsets.UTF_8);
            java.util.regex.Matcher m = java.util.regex.Pattern
                    .compile("<key>" + java.util.regex.Pattern.quote(key) + "</key>\\s*<string>([^<]*)</string>").matcher(s);
            return m.find() ? m.group(1) : null;
        }
        private static long be(byte[] b, int off, int n) { long v = 0; for (int i = 0; i < n; i++) v = (v << 8) | (b[off + i] & 0xff); return v; }
        private static String binary(byte[] b, String key) {
            int t = b.length - 32;
            int offSize = b[t + 6] & 0xff, refSize = b[t + 7] & 0xff;
            long top = be(b, t + 16, 8), tableOff = be(b, t + 24, 8);
            int[] offs = null;
            long nObj = be(b, t + 8, 8);
            offs = new int[(int) nObj];
            for (int i = 0; i < nObj; i++) offs[i] = (int) be(b, (int) tableOff + i * offSize, offSize);
            int o = offs[(int) top];
            int marker = b[o] & 0xff;
            if ((marker >> 4) != 0xD) return null;
            int[] cnt = new int[1]; int start = lengthAndStart(b, o, cnt);
            for (int i = 0; i < cnt[0]; i++) {
                int k = (int) be(b, start + i * refSize, refSize);
                int v = (int) be(b, start + (cnt[0] + i) * refSize, refSize);
                if (key.equals(str(b, offs[k]))) return str(b, offs[v]);
            }
            return null;
        }
        private static int lengthAndStart(byte[] b, int o, int[] cnt) {
            int low = b[o] & 0x0f;
            if (low != 0xf) { cnt[0] = low; return o + 1; }
            int intMarker = b[o + 1] & 0xff, n = 1 << (intMarker & 0xf);
            cnt[0] = (int) be(b, o + 2, n);
            return o + 2 + n;
        }
        private static String str(byte[] b, int o) {
            int type = (b[o] & 0xff) >> 4; int[] cnt = new int[1]; int s = lengthAndStart(b, o, cnt);
            if (type == 0x5) return new String(b, s, cnt[0], StandardCharsets.US_ASCII);
            if (type == 0x6) return new String(b, s, cnt[0] * 2, StandardCharsets.UTF_16BE);
            if (type == 0x8) return new String(b, s, cnt[0], StandardCharsets.UTF_8);   // bplist 1.0 UTF-8 string
            return null;
        }
    }
}
