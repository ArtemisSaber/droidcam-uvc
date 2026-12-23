CFLAGS ?= -O3 -g
CFLAGS += -Wall -Wextra -D_FORTIFY_SOURCE=3 -fstack-protector-strong -fPIE
CXXFLAGS ?= -O2 -g
CXXFLAGS += -std=c++20 -Wall -Wextra -fPIC $(shell pkg-config --cflags Qt6Widgets Qt6Network Qt6DBus)
LDFLAGS += -pie -Wl,-z,relro,-z,now

all: droidcam-uvc droidcam-uvc-gui droidcam-pipewire

SRC = droidcam-uvc.c usb.c phone.c center.c steady.c sandbox.c util.c face.o
PWSRC = pipewire.c phone.c center.c steady.c sandbox.c util.c face.o
LIBS = -lturbojpeg -lusbmuxd-2.0 -lseccomp -lpthread -lstdc++ -lm
# The face detector. Letting the compiler reorder its sums makes it more than twice as fast.
face.o: face.cpp common.h $(wildcard yunet/*)
	$(CXX) -O3 -g -std=c++20 -Wall -Wextra -fstack-protector-strong -fPIE -fno-signed-zeros -fno-trapping-math -fassociative-math -c -o $@ $<

droidcam-uvc: $(SRC) common.h waiting.jpg switching.jpg
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $(SRC) $(LIBS)

droidcam-pipewire: $(PWSRC) common.h waiting.jpg switching.jpg
	$(CC) $(CFLAGS) $(shell pkg-config --cflags libpipewire-0.3) $(LDFLAGS) -o $@ $(PWSRC) \
		$(shell pkg-config --libs libpipewire-0.3) $(LIBS)

droidcam-uvc-gui: gui.cpp
	$(CXX) $(CXXFLAGS) $(LDFLAGS) -o $@ $< $(shell pkg-config --libs Qt6Widgets Qt6Network Qt6DBus)

# Needs appimagetool; see appimage.sh.
appimage: droidcam-uvc-gui droidcam-pipewire droidcam-uvc
	./appimage.sh

# ---------- tests ----------
# make check: unit tests. make check SAN=1: the same with sanitizers. make e2e: the real programs with a
# simulated phone; needs PipeWire and Python, but no phone, no root and no devices. E2E=UsbCamera runs one group.
T = build/test$(if $(SAN),-san)
TFLAGS = -g -O1 -Wall -Wextra -I. $(if $(SAN),-fsanitize=address$(comma)undefined -fno-sanitize-recover=undefined)
comma := ,

$(T)/unit_phone: tests/unit_phone.c tests/check.h phone.c center.c steady.c util.c sandbox.c face.o common.h
	@mkdir -p $(@D)
	$(CC) $(TFLAGS) -o $@ $< center.c steady.c util.c sandbox.c face.o $(LIBS)
$(T)/unit_usb: tests/unit_usb.c tests/check.h usb.c util.c sandbox.c common.h
	@mkdir -p $(@D)
	$(CC) $(TFLAGS) -o $@ $< util.c sandbox.c $(LIBS)
$(T)/gui/unit_gui: tests/unit_gui.cpp tests/check.h gui.cpp
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) $(TFLAGS) -o $@ $< $(shell pkg-config --libs Qt6Widgets Qt6Network Qt6DBus)

check: $(T)/unit_phone $(T)/unit_usb $(T)/gui/unit_gui
	tests/next_version.sh
	$(T)/unit_phone
	$(T)/unit_usb
	ASAN_OPTIONS=detect_leaks=0 $(T)/gui/unit_gui

# The webcam program with its USB port in a plain folder, and a shim that hands the port to the test.
$(T)/droidcam-uvc: $(SRC) common.h
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) '-DVHCI="sys/"' $(LDFLAGS) -o $@ $(SRC) $(LIBS)
$(T)/vhci_shim.so: tests/vhci_shim.c
	@mkdir -p $(@D)
	$(CC) -O1 -Wall -Wextra -shared -fPIC -o $@ $<
$(T)/pwclient: tests/pwclient.c
	@mkdir -p $(@D)
	$(CC) -O1 -g -Wall -Wextra $(shell pkg-config --cflags libpipewire-0.3) -o $@ $< $(shell pkg-config --libs libpipewire-0.3)

e2e: droidcam-pipewire $(T)/droidcam-uvc $(T)/vhci_shim.so $(T)/pwclient
	python3 tests/e2e.py -v $(E2E)

clean:
	rm -f face.o droidcam-uvc droidcam-uvc-gui droidcam-pipewire Phone_Webcam-*.AppImage
	rm -rf build

.PHONY: all appimage clean check e2e
