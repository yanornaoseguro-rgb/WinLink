package com.winlator.link;

import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.Service;
import android.content.Context;
import android.content.Intent;
import android.content.pm.ServiceInfo;
import android.os.Build;
import android.os.IBinder;
import android.os.PowerManager;
import android.os.SystemClock;
import android.util.Log;

import com.winlator.XServerDisplayActivity;
import com.winlator.container.Container;
import com.winlator.container.ContainerManager;
import com.winlator.inputcontrols.ExternalController;
import com.winlator.inputcontrols.GamepadState;
import com.winlator.winhandler.MouseEventFlags;
import com.winlator.winhandler.WinHandler;
import com.winlator.xenvironment.ImageFs;
import com.winlator.xserver.Drawable;
import com.winlator.xserver.Pointer;
import com.winlator.xserver.Window;
import com.winlator.xserver.XKeycode;
import com.winlator.xserver.XServer;

import java.io.File;
import java.io.IOException;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.StandardCopyOption;
import java.util.ArrayList;
import java.util.List;
import java.util.Locale;
import java.util.concurrent.atomic.AtomicBoolean;

public class HeadlessStreamService extends Service {
    private static final String TAG = "WLHeadless";

    public static final String ACTION_START = "com.winlator.link.action.START";
    public static final String ACTION_STOP = "com.winlator.link.action.STOP";
    public static final String EXTRA_EXE = "exe_path";
    public static final String EXTRA_PROFILE = "profile";            // "3D" | "APP"
    public static final String EXTRA_CONTAINER_ID = "container_id";
    public static final String EXTRA_WIDTH = "width";
    public static final String EXTRA_HEIGHT = "height";
    public static final String EXTRA_FPS = "fps";
    public static final String EXTRA_BITRATE_KBPS = "bitrate_kbps";
    public static final String EXTRA_CODEC = "codec";                // "H264" | "H265"
    public static final String EXTRA_HEADLESS = "wl_headless";
    public static final String EXTRA_SHORTCUT_PATH = "shortcut_path";
    public static final String HOOK_LIB = "libwinlatorfs_hook.so";
    public static final String REMOTE_MOUNT = "/mnt/pc_drive";

    private static final String CHANNEL_ID = "wl_headless";
    private static final int NOTIF_ID = 0x574C;

    private static final int HDR = 24;
    private static final int MAGIC = 0x4B4E4C57;
    private static final int T_KEY = 0x03;
    private static final int T_MOUSE = 0x04;
    private static final int T_PAD = 0x05;
    private static final int T_CFG = 0x06;

    // ------------------------------------------------------------------ sessao compartilhada com a activity

    public static final class Session {
        private static final Object LOCK = new Object();
        private static XServer xServer;
        private static WinHandler winHandler;
        private static Runnable exitAction;
        private static Runnable endedCallback;

        private Session() {}

        static void prepare(Runnable ended) {
            synchronized (LOCK) {
                xServer = null;
                winHandler = null;
                exitAction = null;
                endedCallback = ended;
            }
        }

        /** Chamado por XServerDisplayActivity quando o ambiente Wine ja iniciou. */
        public static void publish(XServer xs, WinHandler wh, Runnable exit) {
            synchronized (LOCK) {
                xServer = xs;
                winHandler = wh;
                exitAction = exit;
                LOCK.notifyAll();
            }
        }

        /** Chamado por XServerDisplayActivity.onDestroy(). */
        public static void clear() {
            Runnable cb;
            synchronized (LOCK) {
                cb = endedCallback;
                endedCallback = null;
                exitAction = null;
                xServer = null;
                winHandler = null;
            }
            if (cb != null) cb.run();
        }

        static void detachEnded() {
            synchronized (LOCK) {
                endedCallback = null;
            }
        }

        static void requestExit() {
            Runnable r;
            synchronized (LOCK) {
                r = exitAction;
                exitAction = null;
            }
            if (r != null) r.run();
        }

        static XServer xServer() {
            synchronized (LOCK) {
                return xServer;
            }
        }

        static WinHandler winHandler() {
            synchronized (LOCK) {
                return winHandler;
            }
        }

        static boolean await(long timeoutMs) {
            long end = SystemClock.uptimeMillis() + timeoutMs;
            synchronized (LOCK) {
                while (xServer == null || winHandler == null) {
                    long left = end - SystemClock.uptimeMillis();
                    if (left <= 0) return false;
                    try {
                        LOCK.wait(left);
                    } catch (InterruptedException e) {
                        Thread.currentThread().interrupt();
                        return false;
                    }
                }
                return true;
            }
        }
    }

    // ------------------------------------------------------------------ configuracao

    private static final class Config {
        String exe;
        boolean is3d;
        int containerId;
        int width;
        int height;
        int fps;
        int bitrateKbps;
        int codec;

        static Config from(Intent i) {
            String exe = i.getStringExtra(EXTRA_EXE);
            if ((exe == null || exe.trim().isEmpty()) && i.getData() != null) exe = i.getData().getPath();
            if (exe == null || exe.trim().isEmpty()) return null;
            String p = i.getStringExtra(EXTRA_PROFILE);
            boolean is3d = false;
            if (p != null) {
                if (p.equalsIgnoreCase("3D")) is3d = true;
                else if (!p.equalsIgnoreCase("APP")) return null;
            }
            Config c = new Config();
            c.exe = exe.trim();
            c.is3d = is3d;
            c.containerId = i.getIntExtra(EXTRA_CONTAINER_ID, 1);
            c.width = even(clamp(i.getIntExtra(EXTRA_WIDTH, 1280), 320, 7680));
            c.height = even(clamp(i.getIntExtra(EXTRA_HEIGHT, 720), 240, 4320));
            c.fps = clamp(i.getIntExtra(EXTRA_FPS, 60), 5, 144);
            c.bitrateKbps = clamp(i.getIntExtra(EXTRA_BITRATE_KBPS, 8000), 500, 100000);
            String codec = i.getStringExtra(EXTRA_CODEC);
            boolean hevc = codec != null && (codec.equalsIgnoreCase("H265") || codec.equalsIgnoreCase("HEVC"));
            c.codec = hevc ? MediaEncoder.CODEC_H265 : MediaEncoder.CODEC_H264;
            return c;
        }

        private static int clamp(int v, int lo, int hi) {
            return Math.max(lo, Math.min(hi, v));
        }

        private static int even(int v) {
            return v & ~1;
        }
    }

    // ------------------------------------------------------------------ estado do servico

    private final AtomicBoolean running = new AtomicBoolean(false);
    private volatile MediaEncoder encoder;
    private volatile boolean profile3d;
    private volatile ExternalController pad;
    private Thread sessionThread;
    private Thread frameThread;
    private Thread inputThread;
    private PowerManager.WakeLock wakeLock;
    private final XKeycode[] keyTable = new XKeycode[256];

    @Override
    public void onCreate() {
        super.onCreate();
        for (XKeycode k : XKeycode.values()) keyTable[k.id & 0xFF] = k;
    }

    @Override
    public IBinder onBind(Intent intent) {
        return null;
    }

    @Override
    public int onStartCommand(Intent intent, int flags, int startId) {
        if (intent != null && ACTION_STOP.equals(intent.getAction())) {
            stopSelf();
            return START_NOT_STICKY;
        }
        startForegroundCompat();
        Config cfg = intent != null ? Config.from(intent) : null;
        if (cfg == null) {
            Log.e(TAG, "Intent invalido: informe exe_path e profile (3D|APP)");
            stopSelf();
            return START_NOT_STICKY;
        }
        if (!running.compareAndSet(false, true)) return START_NOT_STICKY;
        profile3d = cfg.is3d;
        PowerManager pm = (PowerManager) getSystemService(Context.POWER_SERVICE);
        wakeLock = pm.newWakeLock(PowerManager.PARTIAL_WAKE_LOCK, "winlator:headless");
        wakeLock.acquire();
        sessionThread = new Thread(() -> runSession(cfg), "wl-headless-session");
        sessionThread.start();
        return START_NOT_STICKY;
    }

    @Override
    public void onDestroy() {
        shutdown();
        super.onDestroy();
    }

    private void startForegroundCompat() {
        NotificationManager nm = getSystemService(NotificationManager.class);
        nm.createNotificationChannel(new NotificationChannel(CHANNEL_ID, "WinlatorLink", NotificationManager.IMPORTANCE_LOW));
        Notification n = new Notification.Builder(this, CHANNEL_ID)
                .setContentTitle("WinlatorLink")
                .setContentText("Streaming headless ativo")
                .setSmallIcon(getApplicationInfo().icon)
                .setOngoing(true)
                .build();
        if (Build.VERSION.SDK_INT >= 29) {
            startForeground(NOTIF_ID, n, ServiceInfo.FOREGROUND_SERVICE_TYPE_DATA_SYNC);
        } else {
            startForeground(NOTIF_ID, n);
        }
    }

    // ------------------------------------------------------------------ sessao

    private void runSession(Config cfg) {
        try {
            Container container = new ContainerManager(this).getContainerById(cfg.containerId);
            if (container == null) throw new IOException("Container " + cfg.containerId + " nao encontrado");

            installHook();
            mountRemoteDrive(this, container);
            File shortcut = writeShortcut(cfg, container);

            Session.prepare(this::stopSelf);
            Intent launch = new Intent(this, XServerDisplayActivity.class)
                    .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_CLEAR_TOP)
                    .putExtra(EXTRA_CONTAINER_ID, container.id)
                    .putExtra(EXTRA_SHORTCUT_PATH, shortcut.getPath())
                    .putExtra(EXTRA_HEADLESS, true)
                    .putExtra(EXTRA_PROFILE, cfg.is3d ? "3D" : "APP");
            startActivity(launch);

            if (!Session.await(180_000L)) throw new IOException("Sessao Wine nao iniciou a tempo");
            if (!running.get()) return;

            ExternalController controller = new ExternalController();
            Session.winHandler().setCurrentController(controller);
            pad = controller;

            MediaEncoder enc = new MediaEncoder(cfg.codec, cfg.width, cfg.height, cfg.fps, cfg.bitrateKbps, 1, true);
            encoder = enc;

            frameThread = new Thread(() -> frameLoop(cfg.width, cfg.height, cfg.fps), "wl-headless-frames");
            inputThread = new Thread(this::inputLoop, "wl-headless-input");
            frameThread.start();
            inputThread.start();
        } catch (Throwable t) {
            Log.e(TAG, "Falha ao iniciar sessao headless", t);
            stopSelf();
        }
    }

    private void shutdown() {
        if (!running.getAndSet(false)) {
            releaseWakeLock();
            return;
        }
        joinQuietly(inputThread);
        joinQuietly(frameThread);
        MediaEncoder e = encoder;
        encoder = null;
        if (e != null) e.close();
        pad = null;
        Session.detachEnded();
        Session.requestExit();
        releaseWakeLock();
    }

    private void releaseWakeLock() {
        if (wakeLock != null && wakeLock.isHeld()) wakeLock.release();
        wakeLock = null;
    }

    private static void joinQuietly(Thread t) {
        if (t == null || t == Thread.currentThread()) return;
        try {
            t.join(2000);
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
        }
    }

    // ------------------------------------------------------------------ drive Z: / atalho / hook

    /** Aponta dosdevices/z: para /mnt/pc_drive (pasta remota servida pelo hook). */
    public static boolean mountRemoteDrive(Context ctx, Container container) {
        try {
            File mnt = new File(ImageFs.find(ctx).getRootDir(), REMOTE_MOUNT.substring(1));
            if (!mnt.isDirectory() && !mnt.mkdirs()) return false;
            File dos = new File(container.getRootDir(), ".wine/dosdevices");
            if (!dos.isDirectory() && !dos.mkdirs()) return false;
            Path z = new File(dos, "z:").toPath();
            Files.deleteIfExists(z);
            Files.createSymbolicLink(z, new File(REMOTE_MOUNT).toPath());
            return true;
        } catch (IOException | RuntimeException e) {
            Log.e(TAG, "Falha ao montar Z:", e);
            return false;
        }
    }

    private void installHook() {
        try {
            File src = new File(getApplicationInfo().nativeLibraryDir, HOOK_LIB);
            if (!src.isFile()) return;
            File dst = new File(ImageFs.find(this).getRootDir(), "usr/lib/" + HOOK_LIB);
            File parent = dst.getParentFile();
            if (parent != null) parent.mkdirs();
            Files.copy(src.toPath(), dst.toPath(), StandardCopyOption.REPLACE_EXISTING);
        } catch (IOException | RuntimeException e) {
            Log.e(TAG, "Falha ao instalar hook", e);
        }
    }

    static String toDosPath(String p) {
        String s = p.trim();
        if (s.length() >= 3 && Character.isLetter(s.charAt(0)) && s.charAt(1) == ':'
                && (s.charAt(2) == '\\' || s.charAt(2) == '/')) {
            return s.replace('/', '\\');
        }
        String u = s.replace('\\', '/');
        if (u.startsWith(REMOTE_MOUNT)) u = u.substring(REMOTE_MOUNT.length());
        if (!u.startsWith("/")) u = "/" + u;
        return "Z:" + u.replace('/', '\\');
    }

    private File writeShortcut(Config cfg, Container container) throws IOException {
        String dos = toDosPath(cfg.exe);
        StringBuilder sb = new StringBuilder();
        sb.append("[Desktop Entry]\n");
        sb.append("Type=Application\n");
        sb.append("Name=WinlatorLink Headless\n");
        sb.append("Exec=env WINEPREFIX=\"/home/xuser/.wine\" wine \"").append(dos.replace("\\", "\\\\")).append("\"\n");
        sb.append("[Extra Data]\n");
        sb.append(String.format(Locale.US, "container_id=%d\n", container.id));
        sb.append(String.format(Locale.US, "screenSize=%dx%d\n", cfg.width, cfg.height));
        sb.append("dxwrapper=").append(cfg.is3d ? "dxvk" : "wined3d").append('\n');
        sb.append("envVars=LD_PRELOAD=/usr/lib/").append(HOOK_LIB).append('\n');
        File f = new File(getCacheDir(), "wl_headless.desktop");
        Files.write(f.toPath(), sb.toString().getBytes(StandardCharsets.UTF_8));
        return f;
    }

    // ------------------------------------------------------------------ captura de frames

    private void frameLoop(int w, int h, int fps) {
        ByteBuffer frame = ByteBuffer.allocateDirect(w * h * 4).order(ByteOrder.nativeOrder());
        long period = 1_000_000_000L / fps;
        long next = System.nanoTime();
        while (running.get()) {
            XServer xs = Session.xServer();
            MediaEncoder enc = encoder;
            if (xs != null && enc != null) {
                try {
                    frame.clear();
                    composite(xs.windowManager.rootWindow, 0, 0, frame, w, h);
                    enc.submitFrame(frame, w * 4);
                } catch (RuntimeException e) {
                    Log.w(TAG, "Frame descartado: " + e);
                }
            }
            next += period;
            long sleep = next - System.nanoTime();
            if (sleep > 0) {
                try {
                    Thread.sleep(sleep / 1_000_000L, (int) (sleep % 1_000_000L));
                } catch (InterruptedException e) {
                    return;
                }
            } else {
                next = System.nanoTime();
            }
        }
    }

    private static void composite(Window win, int ox, int oy, ByteBuffer dst, int w, int h) {
        int x = ox + win.getX();
        int y = oy + win.getY();
        Drawable d = win.getContent();
        if (d != null) {
            ByteBuffer src = d.getData();
            if (src != null) blit(src, win.getWidth(), win.getHeight(), x, y, dst, w, h);
        }
        List<Window> children = new ArrayList<>(win.getChildren());
        for (Window c : children) {
            if (c.isMapped()) composite(c, x, y, dst, w, h);
        }
    }

    private static void blit(ByteBuffer src, int sw, int sh, int x, int y, ByteBuffer dst, int w, int h) {
        int x0 = Math.max(0, x);
        int y0 = Math.max(0, y);
        int x1 = Math.min(w, x + sw);
        int y1 = Math.min(h, y + sh);
        if (x1 <= x0 || y1 <= y0) return;
        int bytes = (x1 - x0) * 4;
        ByteBuffer s = src.duplicate();
        for (int row = y0; row < y1; row++) {
            int so = ((row - y) * sw + (x0 - x)) * 4;
            if (so < 0 || so + bytes > s.capacity()) break;
            s.clear();
            s.position(so);
            s.limit(so + bytes);
            dst.position((row * w + x0) * 4);
            dst.put(s);
        }
    }

    // ------------------------------------------------------------------ entrada remota (0x03 / 0x04 / 0x05 / 0x06)

    private void inputLoop() {
        byte[] buf = new byte[HDR + 512];
        while (running.get()) {
            MediaEncoder enc = encoder;
            if (enc == null) return;
            int n = enc.pollPacket(buf, 50);
            if (n < 0) return;
            if (n > HDR) {
                try {
                    dispatch(buf, n);
                } catch (RuntimeException e) {
                    Log.w(TAG, "Pacote de entrada ignorado: " + e);
                }
            }
        }
    }

    private void dispatch(byte[] b, int len) {
        ByteBuffer p = ByteBuffer.wrap(b, 0, len).order(ByteOrder.LITTLE_ENDIAN);
        if (p.getInt(0) != MAGIC) return;
        int type = p.get(4) & 0xFF;
        int size = p.getInt(8);
        if (size < 0 || HDR + size > len) return;
        p.position(HDR);
        XServer xs = Session.xServer();
        WinHandler wh = Session.winHandler();
        if (xs == null || wh == null) return;

        switch (type) {
            case T_KEY: {
                int scancode = p.getShort() & 0xFFFF;
                p.getShort();
                int action = p.get() & 0xFF;
                XKeycode k = toXKeycode(scancode);
                if (k == null) return;
                if (action == 1) xs.injectKeyPress(k);
                else xs.injectKeyRelease(k);
                break;
            }
            case T_MOUSE: {
                int action = p.get() & 0xFF;
                int button = p.get() & 0xFF;
                int wheel = p.getShort();
                int x = p.getInt();
                int y = p.getInt();
                int dx = p.getShort();
                int dy = p.getShort();
                handleMouse(xs, wh, action, button, wheel, x, y, dx, dy);
                break;
            }
            case T_PAD: {
                int padId = p.get() & 0xFF;
                p.get();
                if (padId != 0) return;
                int buttons = p.getShort() & 0xFFFF;
                int lt = p.get() & 0xFF;
                int rt = p.get() & 0xFF;
                int lx = p.getShort();
                int ly = p.getShort();
                int rx = p.getShort();
                int ry = p.getShort();
                handlePad(wh, buttons, lt, rt, lx, ly, rx, ry);
                break;
            }
            case T_CFG: {
                p.getShort();
                p.getShort();
                p.get();
                p.get();
                p.get();
                p.get();
                p.getInt();
                long bitrate = p.getInt() & 0xFFFFFFFFL;
                MediaEncoder enc = encoder;
                if (enc != null) {
                    if (bitrate >= 500 && bitrate <= 100000) enc.setBitrate((int) bitrate);
                    enc.requestKeyframe();
                }
                break;
            }
            default:
                break;
        }
    }

    private void handleMouse(XServer xs, WinHandler wh, int action, int button, int wheel,
                             int x, int y, int dx, int dy) {
        switch (action) {
            case 0: // Move
                if (profile3d && (dx != 0 || dy != 0)) {
                    if (xs.isRelativeMouseMovement()) wh.mouseEvent(MouseEventFlags.MOVE, dx, dy, 0);
                    else xs.injectPointerMoveDelta(dx, dy);
                } else if (x >= 0 && y >= 0) {
                    xs.injectPointerMove(x, y);
                } else if (dx != 0 || dy != 0) {
                    xs.injectPointerMoveDelta(dx, dy);
                }
                break;
            case 1: // Down
            case 2: { // Up
                Pointer.Button btn = toButton(button);
                if (btn == null) return;
                if (action == 1) {
                    if (!profile3d && x >= 0 && y >= 0) xs.injectPointerMove(x, y);
                    xs.injectPointerButtonPress(btn);
                } else {
                    xs.injectPointerButtonRelease(btn);
                }
                break;
            }
            case 3: { // Wheel
                if (wheel == 0) return;
                Pointer.Button btn = wheel > 0 ? Pointer.Button.BUTTON_SCROLL_UP : Pointer.Button.BUTTON_SCROLL_DOWN;
                int ticks = Math.max(1, Math.abs(wheel) / 120);
                for (int i = 0; i < ticks; i++) {
                    xs.injectPointerButtonPress(btn);
                    xs.injectPointerButtonRelease(btn);
                }
                break;
            }
            default:
                break;
        }
    }

    private static Pointer.Button toButton(int b) {
        switch (b) {
            case 0: return Pointer.Button.BUTTON_LEFT;
            case 1: return Pointer.Button.BUTTON_RIGHT;
            case 2: return Pointer.Button.BUTTON_MIDDLE;
            default: return null;
        }
    }

    private void handlePad(WinHandler wh, int b, int lt, int rt, int lx, int ly, int rx, int ry) {
        ExternalController c = pad;
        if (c == null) return;
        GamepadState st = c.state;
        // bits XInput: 0x1 up, 0x2 down, 0x4 left, 0x8 right, 0x10 start, 0x20 back, 0x40 L3, 0x80 R3,
        // 0x100 LB, 0x200 RB, 0x1000 A, 0x2000 B, 0x4000 X, 0x8000 Y
        st.dpad[0] = (b & 0x0001) != 0;
        st.dpad[1] = (b & 0x0008) != 0;
        st.dpad[2] = (b & 0x0002) != 0;
        st.dpad[3] = (b & 0x0004) != 0;
        st.setPressed(0, (b & 0x1000) != 0);  // A
        st.setPressed(1, (b & 0x2000) != 0);  // B
        st.setPressed(2, (b & 0x4000) != 0);  // X
        st.setPressed(3, (b & 0x8000) != 0);  // Y
        st.setPressed(4, (b & 0x0100) != 0);  // L1
        st.setPressed(5, (b & 0x0200) != 0);  // R1
        st.setPressed(6, (b & 0x0020) != 0);  // SELECT
        st.setPressed(7, (b & 0x0010) != 0);  // START
        st.setPressed(8, (b & 0x0040) != 0);  // L3
        st.setPressed(9, (b & 0x0080) != 0);  // R3
        st.triggerL = lt / 255f;
        st.triggerR = rt / 255f;
        st.thumbLX = axis(lx);
        st.thumbLY = -axis(ly);  // XInput: cima positivo; WinHandler espera convencao Android (cima negativo)
        st.thumbRX = axis(rx);
        st.thumbRY = -axis(ry);
        wh.sendGamepadState();
    }

    private static float axis(int v) {
        return Math.max(-1f, Math.min(1f, v / 32767f));
    }

    private XKeycode toXKeycode(int scancode) {
        boolean ext = (scancode & 0xE000) == 0xE000 || (scancode & 0x0100) != 0;
        int sc = scancode & 0xFF;
        int evdev;
        if (ext) {
            switch (sc) {
                case 0x1C: evdev = 96; break;   // KP Enter
                case 0x1D: evdev = 97; break;   // Ctrl direito
                case 0x35: evdev = 98; break;   // KP /
                case 0x38: evdev = 100; break;  // Alt direito
                case 0x47: evdev = 102; break;  // Home
                case 0x48: evdev = 103; break;  // Cima
                case 0x49: evdev = 104; break;  // PgUp
                case 0x4B: evdev = 105; break;  // Esquerda
                case 0x4D: evdev = 106; break;  // Direita
                case 0x4F: evdev = 107; break;  // End
                case 0x50: evdev = 108; break;  // Baixo
                case 0x51: evdev = 109; break;  // PgDn
                case 0x52: evdev = 110; break;  // Insert
                case 0x53: evdev = 111; break;  // Delete
                case 0x5B: evdev = 125; break;  // Win esquerda
                case 0x5C: evdev = 126; break;  // Win direita
                case 0x5D: evdev = 127; break;  // Menu
                default: return null;
            }
        } else {
            if (sc == 0 || sc > 0x58) return null;
            evdev = sc;
        }
        return keyTable[(evdev + 8) & 0xFF];
    }
}