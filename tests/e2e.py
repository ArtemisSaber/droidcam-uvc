#!/usr/bin/env python3
"""End-to-end tests: the real programs with a simulated phone.

No phone, root or devices are needed, and none are touched: PipeWire is a private instance without a
session manager, and the USB port is a folder (see vhci_shim.c). Run with `make e2e`. With
APPIMAGE=path, the packed AppImage is tested too (needs Xvfb).
"""
import glob, os, re, select, shutil, signal, socket, struct, subprocess, sys, tempfile, threading, time, unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BUILD = os.path.join(ROOT, 'build/test')
RED, GREEN, BLUE, WHITE = 81, 145, 41, 235                # the fixtures' quarters, as luma


def wait_for(what, seconds=8):
    end = time.monotonic() + seconds
    while True:
        r = what()
        if r or time.monotonic() > end:
            return r
        time.sleep(0.05)


class Phone:
    """DroidCam, as far as the PC can tell. Sends the fixture of the size it is asked for."""
    def __init__(self, v5=True, damaged=False, face=False):
        self.face = face                                   # a drawn face, whatever size is asked for
        self.v5, self.damaged, self.requests, self.open = v5, damaged, [], 0
        self.s = socket.create_server(('127.0.0.1', 0)); self.port = self.s.getsockname()[1]
        threading.Thread(target=self.accept, daemon=True).start()

    def accept(self):
        while True:
            try: c, _ = self.s.accept()
            except OSError: return
            threading.Thread(target=self.serve, args=(c,), daemon=True).start()

    def serve(self, c):
        self.open += 1
        try:
            with c:
                req = c.recv(256).decode(); self.requests.append(req)
                new = req.startswith('GET /v5/video/jpg/')
                if new and not self.v5: return
                name = 'face' if self.face else re.search(r'jpg/([0-9]+x[0-9]+)', req)[1]
                with open(f'{ROOT}/tests/fixtures/{name}.jpg', 'rb') as f: jpg = f.read()
                if not new: c.sendall(bytes(9))
                n = 0
                while True:
                    n += 1
                    data = bytes(len(jpg)) if self.damaged and n % 2 else jpg
                    c.sendall((struct.pack('>QI', n, len(data)) if new else struct.pack('<I', len(data))) + data)
                    time.sleep(1 / 30)
        except OSError: pass
        finally: self.open -= 1

    def close(self): self.s.close()


class Case(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.mkdtemp(prefix='droidcam-e2e-')
        self.addCleanup(shutil.rmtree, self.dir, ignore_errors=True)
        self.env = {k: v for k, v in os.environ.items() if not k.startswith(('PIPEWIRE', 'DROIDCAM'))}
        self.env['XDG_RUNTIME_DIR'] = self.dir

    def path(self, *p): return os.path.join(self.dir, *p)

    def phone(self, **kw):
        p = Phone(**kw); self.addCleanup(p.close); return p

    def conf(self, phone, **settings):
        lines = {'PHONE_IP': '127.0.0.1', 'PORT': phone.port, **settings}
        with open(self.path('conf.new'), 'w') as f: f.writelines(f'{k}={v}\n' for k, v in lines.items())
        os.replace(self.path('conf.new'), self.path('conf'))

    def start(self, *cmd, log='log', **kw):
        with open(self.path(log), 'ab') as out:
            p = subprocess.Popen(cmd, stdout=out, stderr=out, stdin=subprocess.DEVNULL, env=kw.pop('env', self.env), **kw)
        def stop():
            if p.poll() is None:
                p.terminate()
                try: p.wait(5)
                except subprocess.TimeoutExpired: p.kill(); p.wait()
        self.addCleanup(stop)
        return p

    def log(self, name='log'):
        with open(self.path(name), errors='replace') as f: return f.read()

    def assertLogged(self, text, seconds=8):
        self.assertTrue(wait_for(lambda: text in self.log(), seconds), f'"{text}" not in the log:\n{self.log()}')

    def pipewire(self):
        self.start('pipewire', log='pipewire.log')
        self.assertTrue(wait_for(lambda: os.path.exists(self.path('pipewire-0'))), 'PipeWire did not start')

    def view(self, fmt, w, h, fps=30, seconds=2):
        """Use the camera like an application does: (number of pictures, the last one)."""
        out = self.path('picture')
        if os.path.exists(out): os.unlink(out)
        r = subprocess.run([f'{BUILD}/pwclient', 'droidcam', fmt, str(w), str(h), str(fps), str(seconds), out],
                           env=self.env, capture_output=True, text=True, timeout=seconds + 10)
        if not os.path.exists(out): return 0, b''
        with open(out, 'rb') as f: return int(r.stdout or 0), f.read()

    def assertQuarters(self, yuyv, w, h, expected):
        self.assertEqual(len(yuyv), w * h * 2)
        got = [yuyv[(y * w + x) * 2] for y in (h // 4, 3 * h // 4) for x in (w // 4, 3 * w // 4)]
        for g, e in zip(got, expected): self.assertAlmostEqual(g, e, delta=8, msg=f'{got} is not {expected}')


def jpeg_size(b):
    i = 2
    while i < len(b) - 9:
        if b[i] == 0xff and 0xc0 <= b[i + 1] <= 0xc2: return struct.unpack('>HH', b[i + 5:i + 9])[::-1]
        i += 2 + struct.unpack('>H', b[i + 2:i + 4])[0]


class PipeWireCamera(Case):
    def camera(self, phone, **settings):
        self.conf(phone, **settings); self.pipewire()
        p = self.start(f'{ROOT}/droidcam-pipewire', '-c', self.path('conf'), '-s', self.dir)
        self.assertLogged('is ready')
        return p

    def test_formats(self):
        phone = self.phone(); p = self.camera(phone)
        self.assertEqual(phone.requests, [], 'the phone is only contacted while the camera is used')
        n, pic = self.view('yuyv', 1280, 720)
        self.assertGreater(n, 15); self.assertQuarters(pic, 1280, 720, [RED, GREEN, BLUE, WHITE])
        n, pic = self.view('mjpeg', 1920, 1080)
        self.assertGreater(n, 5); self.assertEqual(jpeg_size(pic), (1920, 1080))
        self.assertIn('1920x1080', phone.requests[-1])
        self.assertTrue(wait_for(lambda: phone.open == 0), 'the phone is let go when nobody watches')
        p.terminate(); self.assertEqual(p.wait(5), 0)

    def test_live_settings(self):
        phone = self.phone(); self.camera(phone, RESOLUTION='480p')
        self.assertLogged('offered again')
        self.assertEqual(self.view('yuyv', 1280, 720, seconds=1)[0], 0, 'only the chosen size is offered')
        self.conf(phone, RESOLUTION='480p', ROTATE=180)
        self.assertLogged('rotate 180')
        self.assertQuarters(self.view('yuyv', 640, 480)[1], 640, 480, [WHITE, BLUE, GREEN, RED])

    def test_center_stage(self):
        def person(pic, w, h):                             # hair and clothes are darker than the wall
            dark = [i % w for i in range(0, w * h, 7) if pic[i * 2] < 100]
            return sum(dark) / len(dark) / w, len(dark) * 7 / (w * h)
        phone = self.phone(face=True); p = self.camera(phone)
        x, size = person(self.view('yuyv', 1280, 720)[1], 1280, 720)
        self.assertAlmostEqual(x, 0.70, delta=0.02); self.assertIn('1280x720', phone.requests[-1])
        self.conf(phone, CENTER_STAGE='yes'); self.assertLogged('center stage yes'); self.assertLogged('offered again')
        self.assertEqual(self.view('mjpeg', 1920, 1080, seconds=1)[0], 0, 'at most 720p')
        n, pic = self.view('yuyv', 1280, 720, seconds=6)
        near_x, near_size = person(pic, 1280, 720)
        self.assertGreater(n, 60); self.assertLess(near_x, x - 0.05); self.assertGreater(near_size, size * 1.3)
        self.assertIn('1920x1080', phone.requests[-1])     # more detail than the app gets, to zoom into
        self.assertIsNone(p.poll())

    def test_stabilize(self):
        phone = self.phone(); p = self.camera(phone, STABILIZE='yes', ROTATE=180)
        n, pic = self.view('yuyv', 1280, 720)
        self.assertGreater(n, 15); self.assertQuarters(pic, 1280, 720, [WHITE, BLUE, GREEN, RED])
        self.assertIn('1920x1080', phone.requests[-1]); self.assertIsNone(p.poll())

    def test_upright(self):
        phone = self.phone(); self.camera(phone, ROTATE=90); self.assertLogged('offered again')
        self.assertQuarters(self.view('yuyv', 720, 1280)[1], 720, 1280, [BLUE, RED, WHITE, GREEN])
        self.assertIn('1280x720', phone.requests[-1])
        self.assertEqual(jpeg_size(self.view('mjpeg', 1080, 1920)[1]), (1080, 1920))
        self.assertEqual(self.view('yuyv', 1280, 720, seconds=1)[0], 0, 'only upright sizes are offered')
        self.conf(phone, ROTATE=90, FILL='yes'); self.assertTrue(wait_for(lambda: self.log().count('offered again') == 2))
        self.assertQuarters(self.view('yuyv', 1280, 720)[1], 1280, 720, [BLUE, RED, WHITE, GREEN])

    def test_auto_rotate(self):
        phone = self.phone(face=True); p = self.camera(phone, ROTATE=180, AUTO_ROTATE='yes')
        before = self.view('yuyv', 640, 480, seconds=1)[1]; after = self.view('yuyv', 640, 480, seconds=5)[1]
        self.assertLogged('turned by 0 degrees'); self.assertEqual(self.log().count('turned it'), 1)
        def person(pic):                                   # the middle of what is darker than the wall, without the black bars
            dark = [i % 640 for i in range(640 * 70, 640 * 410) if pic[i * 2] < 100]; return sum(dark) / len(dark) / 640
        self.assertAlmostEqual(person(before), 0.3, delta=0.03); self.assertAlmostEqual(person(after), 0.7, delta=0.03)
        self.assertIsNone(p.poll())

    def test_older_droidcam(self):
        phone = self.phone(v5=False); self.camera(phone)
        self.assertQuarters(self.view('yuyv', 640, 480, seconds=6)[1], 640, 480, [RED, GREEN, BLUE, WHITE])
        self.assertTrue(phone.requests[-1].startswith('CMD /v3/'))

    def test_damaged_pictures(self):
        p = self.camera(self.phone(damaged=True))
        self.assertQuarters(self.view('yuyv', 640, 480)[1], 640, 480, [RED, GREEN, BLUE, WHITE])
        self.assertIsNone(p.poll())

    def test_preview(self):
        self.camera(self.phone())
        with socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET) as s:
            s.connect(self.path('control.sock')); s.settimeout(5)
            s.send(b'v' + struct.pack('<H', 640))
            jpg, status, end = b'', '', time.monotonic() + 8
            while time.monotonic() < end:
                m = s.recv(65536)
                if m[:1] == b'S': status = m[1:].decode(); continue
                _, offset, total = struct.unpack('<III', m[1:13])
                jpg = m[13:] if offset == 0 else jpg + m[13:]
                if len(jpg) == total and 'phone=streaming' in status: break
        self.assertIn('phone=streaming', status); self.assertIn('phone_size=1280x720', status)
        self.assertEqual(jpeg_size(jpg), (640, 360))

    def test_starts_on_a_busy_pc(self):
        """Many starts on one processor: the sandbox must wait for new threads to be set up."""
        self.conf(self.phone()); self.pipewire()
        cpu = {min(os.sched_getaffinity(0))}
        for i in range(12):
            os.mkdir(self.path(f'r{i}'))
        ps = [self.start(f'{ROOT}/droidcam-pipewire', '-c', self.path('conf'), '-s', self.path(f'r{i}'),
                         preexec_fn=lambda: os.sched_setaffinity(0, cpu)) for i in range(12)]
        self.assertTrue(wait_for(lambda: self.log().count('is ready') == 12, 15), self.log())
        time.sleep(1)
        self.assertEqual([p.poll() for p in ps], [None] * 12, self.log())


class UsbHost:
    """The kernel's part of USB/IP: sends requests to the camera and collects its pictures."""
    def __init__(self, sock): self.s, self.seq = sock, 0; sock.settimeout(8)

    def read(self, n):
        b = b''
        while len(b) < n:
            r = self.s.recv(n - len(b))
            if not r: raise EOFError('unplugged')
            b += r
        return b

    def submit(self, ep, length, setup=bytes(8), out=None):
        self.seq += 1
        self.s.sendall(struct.pack('>5I5i8s', 1, self.seq, 0x10002, out is None, ep, 0, length, 0, 0, 0, setup) + (out or b''))

    def reply(self, has_data=True):
        _, seq, _, _, _, status, actual = struct.unpack('>5I2i', self.read(48)[:28])
        return seq, status, self.read(actual) if has_data and actual > 0 else b''

    def get(self, kind, request, value, index, length):
        self.submit(0, length, struct.pack('<BBHHH', kind, request, value, index, length)); return self.reply()[1:]

    def choose(self, fmt, frame, fps):
        c = struct.pack('<HBBI', 1, fmt, frame, 10000000 // fps).ljust(34, b'\0')
        for selector in (1, 2):                            # probe, commit
            self.submit(0, 34, struct.pack('<BBHHH', 0x21, 1, selector << 8, 1, 34), c)
            assert self.reply(False)[1] == 0

    def pictures(self, seconds):
        end, pic = time.monotonic() + seconds, b''
        for _ in range(8): self.submit(1, 16384)
        while time.monotonic() < end:
            _, status, data = self.reply(); assert status == 0
            pic += data[2:]
            if data[1] & 2: yield pic; pic = b''
            self.submit(1, 16384)


class UsbCamera(Case):
    def setUp(self):
        super().setUp()
        for d in ('bin', 'sys', 'run'): os.mkdir(self.path(d))
        for f in ('attach', 'detach'): open(self.path('sys', f), 'w').close()
        with open(self.path('sys/status'), 'w') as f: f.write('hub port sta spd dev      sockfd local_busid\nhs  0000 004 000 00000000 000000 0-0\n')
        self.script('chown', f'echo "$1" >> {self.path("owners")}')
        self.script('systemd-run', f'echo "$*" >> {self.path("asked")}\nwhile [ "${{1#--}}" != "$1" ]; do shift; done\nexec "$@"')
        self.listen = socket.socket(socket.AF_UNIX); self.listen.bind(self.path('host')); self.listen.listen(); self.listen.settimeout(8)
        self.addCleanup(self.listen.close); self.conn = None
        self.env |= {'PATH': f"{self.path('bin')}:{self.env['PATH']}", 'VHCI_SHIM_SOCK': self.path('host'), 'LD_PRELOAD': f'{BUILD}/vhci_shim.so'}

    def script(self, name, body):
        with open(self.path('bin', name), 'w') as f: f.write(f'#!/bin/sh\n{body}\n')
        os.chmod(self.path('bin', name), 0o755)

    def camera(self, phone, **settings):
        self.conf(phone, **settings)
        return self.start(f'{BUILD}/droidcam-uvc', '-c', self.path('conf'), '-u', self.path('run'), cwd=self.dir)

    def plugged(self):
        if not self.conn: self.conn = self.listen.accept()[0]; self.conn.settimeout(8); self.addCleanup(self.conn.close)
        _, fds, _, _ = socket.recv_fds(self.conn, 1, 1)
        s = socket.socket(fileno=fds[0]); self.addCleanup(s.close)
        return UsbHost(s)

    def read(self, name):
        with open(self.path(name)) as f: return f.read()

    def test_webcam(self):
        p = self.camera(self.phone()); usb = self.plugged()
        self.assertTrue(wait_for(lambda: self.read('owners').split() == [str(os.getuid()), '0']), 'the port is given back at once')
        self.assertEqual(self.read('asked').count('--unit=Phone-Webcam '), 1)
        status, dev = usb.get(0x80, 6, 0x0100, 0, 18); self.assertEqual((status, len(dev)), (0, 18))
        status, name = usb.get(0x80, 6, 0x0302, 0x0409, 255); self.assertEqual(name[2:].decode('utf-16le'), 'DroidCam Phone Camera')
        status, cfg = usb.get(0x80, 6, 0x0200, 0, 512); self.assertEqual(len(cfg), struct.unpack('<H', cfg[2:4])[0])
        usb.choose(1, 1, 30)                               # MJPEG 1280x720
        pics = list(usb.pictures(2)); self.assertGreater(len(pics), 10)
        for x in pics: self.assertEqual(jpeg_size(x), (1280, 720)); self.assertEqual(x[-2:], b'\xff\xd9')
        p.terminate(); self.assertEqual(p.wait(5), 0)

    def test_uncompressed(self):
        self.camera(self.phone()); usb = self.plugged()
        usb.choose(2, 2, 30)                               # YUYV 640x480
        self.assertQuarters(list(usb.pictures(2))[-1], 640, 480, [RED, GREEN, BLUE, WHITE])

    def test_upright(self):
        self.camera(self.phone(), ROTATE=270, CENTER_STAGE='yes', STABILIZE='yes'); usb = self.plugged()
        usb.choose(2, 1, 30)                               # YUYV 720x1280
        self.assertQuarters(list(usb.pictures(2))[-1], 720, 1280, [GREEN, WHITE, RED, BLUE])

    def test_sleep(self):
        p = self.camera(self.phone()); usb = self.plugged(); usb.get(0x80, 6, 0x0100, 0, 18)
        self.assertLogged('plugged into port')
        p.send_signal(signal.SIGUSR1); self.assertLogged('unplugged for sleep')
        self.assertRaises((EOFError, ConnectionError), usb.read, 1); self.assertEqual(self.read('sys/detach'), '0')
        p.send_signal(signal.SIGUSR2)
        self.assertEqual(self.plugged().get(0x80, 6, 0x0100, 0, 18)[0], 0)
        self.assertEqual(self.read('asked').count('--unit='), 1, 'waking up must not ask for the password')

    def test_new_size_plugs_in_again(self):
        phone = self.phone(); self.camera(phone); before = self.plugged().get(0x80, 6, 0x0200, 0, 512)[1]
        self.conf(phone, RESOLUTION='1080p')
        self.assertLess(len(self.plugged().get(0x80, 6, 0x0200, 0, 512)[1]), len(before))

    def test_password_refused(self):
        self.script('systemd-run', 'exit 1')
        p = self.camera(self.phone()); self.assertEqual(p.wait(8), 1); self.assertLogged('was cancelled')

    def test_no_kernel_module(self):
        shutil.rmtree(self.path('sys')); self.script('modprobe', 'exit 1')
        p = self.camera(self.phone()); self.assertEqual(p.wait(8), 1); self.assertLogged('could not be opened')


@unittest.skipUnless(os.environ.get('APPIMAGE'), 'set APPIMAGE to test the packed file')
class AppImage(Case):
    def test_camera_while_open(self):
        phone = self.phone(); self.conf(phone); self.pipewire()
        r, w = os.pipe(); self.start('Xvfb', '-displayfd', str(w), '-screen', '0', '1000x800x24', '-nolisten', 'tcp', log='xvfb.log', pass_fds=[w]); os.close(w)
        self.assertTrue(select.select([r], [], [], 10)[0], 'Xvfb did not start'); display = os.read(r, 16).decode().strip(); os.close(r)
        env = {k: v for k, v in self.env.items() if k not in ('WAYLAND_DISPLAY', 'QT_QPA_PLATFORM')}
        env |= {'DISPLAY': f':{display}', 'QT_QPA_PLATFORM': 'xcb', 'DROIDCAM_UVC_CONF': self.path('conf'), 'TMPDIR': self.dir,
                'DROIDCAM_UVC_SOCK': self.path('control.sock'), 'APPIMAGE_EXTRACT_AND_RUN': '1'}
        self.start(os.path.abspath(os.environ['APPIMAGE']), env=env, start_new_session=True)
        self.assertLogged('is ready', 20)
        self.assertLogged('phone connected', 10)           # the window asks for a preview by itself
        self.assertQuarters(self.view('yuyv', 640, 480)[1], 640, 480, [RED, GREEN, BLUE, WHITE])

        def running(name):
            found = []
            for c in glob.glob('/proc/[0-9]*/cmdline'):
                try:
                    with open(c, 'rb') as f: arg = f.read().split(b'\0')[0].decode(errors='replace')
                except OSError: continue
                if arg.startswith(self.dir) and arg.endswith('/' + name): found.append(int(c.split('/')[2]))
            return found
        gui = running('droidcam-uvc-gui'); self.assertEqual(len(gui), 1); self.assertTrue(running('droidcam-pipewire'))
        os.kill(gui[0], signal.SIGKILL)
        self.assertTrue(wait_for(lambda: not running('droidcam-pipewire')), 'the camera must not outlive its window')


if __name__ == '__main__':
    unittest.main()
