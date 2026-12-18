# droidcam-uvc

Makes a phone running DroidCam appear as a normal USB webcam (`/dev/videoN`) without `v4l2loopback`.
It emulates a UVC camera over the kernel's USB/IP virtual host controller, so only in-tree, signed
modules are used (`vhci_hcd`, `uvcvideo`). Works with Secure Boot and `lockdown=integrity`.

    make && sudo ./install.sh        # install, start now and at boot
    sudo ./install.sh uninstall      # remove everything
    journalctl -u droidcam-uvc -f    # what it is doing

**Phone Webcam** (`droidcam-uvc-gui`) shows a live preview and has buttons for rotation, mirroring,
cropping and finding the phone. It talks to the service over `/run/droidcam-uvc/control.sock`, so it
works while another app is using the camera. The installing user owns `/etc/droidcam-uvc.conf`, so
saving settings needs no password.

USB is tried first (iPhone, through usbmuxd). For Wi-Fi, set `PHONE_IP=` in `/etc/droidcam-uvc.conf`.
`ROTATE`, `MIRROR` and `FILL` in the same file fix the orientation. `RESOLUTION` makes the camera offer only one size. While an app is
using the camera it stays plugged in: only the phone changes resolution, and the new size is offered
once no app has the camera open. `FPS` limits the frame rate, or offers 60; the phone's own Target FPS
setting is the maximum. `PORT` must match the port DroidCam shows. Changes apply live. The phone is contacted only while an app uses the camera.

`droidcam-uvc-sleep.service` unplugs the camera before suspend: the kernel refuses to sleep while a
USB/IP device is attached. Apps that had the camera open need to reopen it after waking.

## Security

Controlling the virtual USB port means being able to plug any device into the PC, a keyboard included.
So the service is two processes with separate users and seccomp allow-lists (`common.h`, `sandbox.c`):

- **USB side** (`droidcam-uvc`) holds the port. It copies finished pictures of a checked length and
  never parses network data, opens files or creates sockets.
- **Phone side** (`droidcam-uvc-net`) talks to the phone and decodes JPEGs. It never has a descriptor
  for the port and can't signal or trace the USB side.

Over Wi-Fi every picture is decoded and encoded again, so a malformed JPEG isn't handed to other apps.

**DroidCam itself has no password or encryption.** While it is open on the phone, anyone on the same
network can connect to port 4747 and watch, whether or not this PC uses Wi-Fi. Close DroidCam when
you're done; with a USB cable you can turn the phone's Wi-Fi off.
