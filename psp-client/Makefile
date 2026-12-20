TARGET = pspdl
OBJS = main.o PspdlUsb.o

CFLAGS = -O2 -G0 -Wall
CXXFLAGS = $(CFLAGS) -fno-exceptions -fno-rtti
ASFLAGS = $(CFLAGS)

LIBS = -lpspumd -lpspkubridge -lpspgu -lpspnet_apctl -lpspnet_resolver -lpsputility -lpspnet_inet -lpspnet -lpsppower -lpsprtc -lpspwlan

EXTRA_TARGETS = EBOOT.PBP pspdl_usb.prx
PSP_EBOOT_TITLE = PSP Downloader

BUILD_PRX = 1
PSP_FW_VERSION = 660

PSPSDK = $(shell psp-config --pspsdk-path)
include $(PSPSDK)/lib/build.mak

# kernel USB driver (usbdrv/), copied next to EBOOT.PBP
pspdl_usb.prx: usbdrv/main.c usbdrv/pdusb.h usbdrv/exports.exp
	$(MAKE) -C usbdrv
	cp usbdrv/pspdl_usb.prx .

clean: clean-usbdrv
clean-usbdrv:
	$(MAKE) -C usbdrv clean
	rm -f pspdl_usb.prx
