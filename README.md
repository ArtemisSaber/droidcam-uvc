# droidcam-uvc

Makes a phone running DroidCam appear as a normal USB webcam (`/dev/videoN`) without `v4l2loopback`.
It emulates a UVC camera over the kernel's USB/IP virtual host controller, so only in-tree, signed
modules are used (`vhci_hcd`, `uvcvideo`). Works with Secure Boot and `lockdown=integrity`.

There are two ways to run it:

| | AppImage | System service |
|---|---|---|
| Installs anything | no | yes, with sudo |
| Kind of camera | PipeWire, or a USB webcam after a password prompt | USB webcam, `/dev/videoN` |
| Seen by | apps that support PipeWire cameras, or every app | every app |
| Available | while it runs; closing the window keeps it in the tray | always |

Only root can create a `/dev/videoN`. For that, click **Show in all apps** in the AppImage. It
asks for your password then and each time it starts, until you turn it off. Nothing is installed.

## AppImage

    make appimage                    # or: APPIMAGETOOL=/path/to/appimagetool-x86_64.AppImage make appimage
    ./Phone_Webcam-x86_64.AppImage

The camera is called "Phone Webcam". Closing the window keeps the app in the tray, so apps can still use the
camera; quit it from the tray icon's menu. Starting it again brings the window back instead of opening a
second camera. Settings are in
`~/.config/droidcam-uvc.conf`. Without "Show in
all apps", some apps need a switch turned on first:

- Firefox: `media.webrtc.camera.allow-pipewire` in `about:config`
- Chrome, Chromium: `chrome://flags/#enable-webrtc-pipewire-camera`
- OBS: add the source "Video Capture Device (PipeWire)"

It needs PipeWire on the system, and for a USB cable `usbmuxd`, which most desktops include. It also needs a
glibc about as new as the PC it was built on. If the system service is installed as well, don't use both
cameras at once: DroidCam accepts only one connection.

## System service

    make && sudo ./install.sh        # install, start now and at boot
    sudo ./install.sh uninstall      # remove everything
    journalctl -u droidcam-uvc -f    # what it is doing

**Phone Webcam** (`droidcam-uvc-gui`) shows a live preview and has buttons for rotation, mirroring,
cropping, center stage and finding the phone. It talks to the service over `/run/droidcam-uvc/control.sock`, so it
works while another app is using the camera. The installing user owns `/etc/droidcam-uvc.conf`, so
saving settings needs no password.

USB is tried first (iPhone, through usbmuxd). For Wi-Fi, set `PHONE_IP=` in `/etc/droidcam-uvc.conf`.
`ROTATE`, `MIRROR` and `FILL` in the same file fix the orientation. Turned by
90 or 270, the camera offers upright sizes such as 720x1280; `FILL=yes` crops to a wide picture instead. `CENTER_STAGE=yes` zooms in on
faces and follows them (see below). `STABILIZE=yes`
evens out shaking. `RESOLUTION` makes the camera offer only one size. While an app is
using the camera it stays plugged in: only the phone changes resolution, and the new size is offered
once no app has the camera open. `FPS` limits the frame rate, or offers 60; the phone's own Target FPS
setting is the maximum. `PORT` must match the port DroidCam shows. Changes apply live. The phone is contacted only while an app uses the camera.

`droidcam-uvc-sleep.service` unplugs the camera before suspend: the kernel refuses to sleep while a
USB/IP device is attached. Apps that had the camera open need to reopen it after waking.

## Center stage

Zooms in on your face, up to 2x, and follows it when you move. It widens the view when somebody joins you,
ignores small faces in the background, and shows everything again when nobody has been seen for two seconds.
Turn it on in the window or with `CENTER_STAGE=yes`.

- Faces are found on this PC by a small neural network that is built in ([YuNet](yunet/README.md)). Nothing is sent anywhere.
- Apps get at most 720p. The phone is still asked for 1080p, and the extra detail is used for zooming in. An app that
  is already using 1080p keeps it, with a softer picture, until it next opens the camera. If your phone sends fewer frames at 1080p, so does the camera.
- There are never black bars, so "Crop to fill" only matters for a picture turned a quarter turn. The picture must be upright: set the rotation, or use auto-rotate.
- It takes more processor time: every picture is encoded again, and about seven a second are searched for faces.
- Leave it off for head tracking, which needs a camera that stays still.

## Auto-rotate

Turns the picture a quarter or half turn when your face isn't upright. Turn it on in the window or with `AUTO_ROTATE=yes`.

- It needs a face in view, and changes only after about a second and a half of agreement. Without a face the picture stays as it is.
- An app that is using the camera keeps its picture size: after a quarter turn it shows black bars until it reopens the camera.
- It starts with `ROTATE`. The window saves what was found there; the service by itself can't, and checks again each time.
- If you lie on your side for a while, it turns the picture for that too.

## Stabilization

Evens out shaking, such as a hand-held phone or a wobbly desk. Turn it on in the window or with `STABILIZE=yes`. It works
alone or together with center stage.

- It cuts off a twentieth of the picture on every side, to have room to move in. The phone is asked for 1080p to make up for it.
- It measures how the background moves, leaving out the people it sees, so it needs some detail there: with only a
  plain wall it does nothing.
- It corrects shifts and roll, not tilting towards or away from you, and can't remove the blur of a fast knock.
- Leave it off for head tracking.

## Security

Controlling the virtual USB port means being able to plug any device into the PC, a keyboard included.
So the service is two processes with separate users and seccomp allow-lists (`common.h`, `sandbox.c`):

- **USB side** (`droidcam-uvc`) holds the port. It copies finished pictures of a checked length and
  never parses network data, opens files or creates sockets.
- **Phone side** (`droidcam-uvc-net`) talks to the phone, decodes JPEGs and finds faces. It never has a descriptor
  for the port and can't signal or trace the USB side.

The AppImage uses the same two processes and seccomp filters, but both run as your user, so it is less
isolated than the service. "Show in all apps" runs a few lines of shell as root (`lend_port` in
`droidcam-uvc.c`) through `systemd-run`, or `pkexec` without systemd. They load `vhci_hcd` and make the port
yours for the moment it takes to open it. No file from the AppImage runs as root.

Over Wi-Fi every picture is decoded and encoded again, so a malformed JPEG isn't handed to other apps.

**DroidCam itself has no password or encryption.** While it is open on the phone, anyone on the same
network can connect to port 4747 and watch, whether or not this PC uses Wi-Fi. Close DroidCam when
you're done; with a USB cable you can turn the phone's Wi-Fi off.

## Development

    make check                       # unit tests; SAN=1 adds the address and undefined-behaviour sanitizers
    make e2e                         # the real programs with a simulated phone
    APPIMAGE=Phone_Webcam-x86_64.AppImage make e2e E2E=AppImage

The tests need no phone, root or devices: PipeWire is a private instance, and the test plays the USB host
that reads the webcam. What they can't cover is the kernel's own driver and the real password prompt.

GitHub Actions runs all of this for every pull request and push to `main`, and keeps the AppImage of each run.
It is built on Debian 12, so it runs on distributions with glibc 2.36 or newer.

Merging a pull request into `main` releases it: the workflow tags the next version, attests the files and
publishes them. It is a patch release unless the pull request has the label `minor` or `major`. To check that a
download was built by this repository's workflow:

    gh attestation verify Phone_Webcam-x86_64.AppImage --repo ArtemisSaber/droidcam-uvc
