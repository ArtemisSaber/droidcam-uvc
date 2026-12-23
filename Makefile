CFLAGS ?= -O3 -g
CFLAGS += -Wall -Wextra -D_FORTIFY_SOURCE=3 -fstack-protector-strong -fPIE
CXXFLAGS ?= -O2 -g
CXXFLAGS += -std=c++20 -Wall -Wextra -fPIC $(shell pkg-config --cflags Qt6Widgets Qt6Network Qt6DBus)
LDFLAGS += -pie -Wl,-z,relro,-z,now

all: droidcam-uvc droidcam-uvc-gui droidcam-pipewire

SRC = droidcam-uvc.c usb.c phone.c sandbox.c util.c
PWSRC = pipewire.c phone.c sandbox.c util.c
droidcam-uvc: $(SRC) common.h waiting.jpg switching.jpg
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $(SRC) -lturbojpeg -lusbmuxd-2.0 -lseccomp -lpthread

droidcam-pipewire: $(PWSRC) common.h waiting.jpg switching.jpg
	$(CC) $(CFLAGS) $(shell pkg-config --cflags libpipewire-0.3) $(LDFLAGS) -o $@ $(PWSRC) \
		$(shell pkg-config --libs libpipewire-0.3) -lturbojpeg -lusbmuxd-2.0 -lseccomp -lpthread

droidcam-uvc-gui: gui.cpp
	$(CXX) $(CXXFLAGS) $(LDFLAGS) -o $@ $< $(shell pkg-config --libs Qt6Widgets Qt6Network Qt6DBus)

# Needs appimagetool; see appimage.sh.
appimage: droidcam-uvc-gui droidcam-pipewire droidcam-uvc
	./appimage.sh

clean:
	rm -f droidcam-uvc droidcam-uvc-gui droidcam-pipewire Phone_Webcam-*.AppImage
	rm -rf build

.PHONY: all appimage clean
