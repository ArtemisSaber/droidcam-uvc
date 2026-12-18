CFLAGS ?= -O3 -g
CFLAGS += -Wall -Wextra -D_FORTIFY_SOURCE=3 -fstack-protector-strong -fPIE
CXXFLAGS ?= -O2 -g
CXXFLAGS += -std=c++20 -Wall -Wextra -fPIC $(shell pkg-config --cflags Qt6Widgets Qt6Network)
LDFLAGS += -pie -Wl,-z,relro,-z,now

all: droidcam-uvc droidcam-uvc-gui

SRC = droidcam-uvc.c usb.c phone.c sandbox.c
droidcam-uvc: $(SRC) common.h waiting.jpg switching.jpg
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $(SRC) -lturbojpeg -lusbmuxd-2.0 -lseccomp -lpthread

droidcam-uvc-gui: gui.cpp
	$(CXX) $(CXXFLAGS) $(LDFLAGS) -o $@ $< $(shell pkg-config --libs Qt6Widgets Qt6Network)

clean:
	rm -f droidcam-uvc droidcam-uvc-gui

.PHONY: all clean
