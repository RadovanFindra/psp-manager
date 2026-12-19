# Kernel USB driver for PSP Downloader -> pspdl_usb.prx
TARGET = pspdl_usb
OBJS = main.o exports.o

USE_KERNEL_LIBS = 1
USE_KERNEL_LIBC = 1
BUILD_PRX = 1

CFLAGS = -Os -G0 -Wall -fno-builtin-printf
ASFLAGS = $(CFLAGS)

LIBS = -lpspusbbus_driver -lpspusb_driver

PSPSDK = $(shell psp-config --pspsdk-path)
include $(PSPSDK)/lib/build_prx.mak

# user-mode import stubs for the app (../PspdlUsb.S)
stubs: exports.exp
	psp-build-exports -s exports.exp
	mv PspdlUsb.S ../PspdlUsb.S
