/* Interface of pspdl_usb.prx, shared by the driver and the app. */
#ifndef PDUSB_H
#define PDUSB_H

#define PDUSB_DRIVER_NAME "PSPDLUSBDriver"
#define PDUSB_VID 0x054C              /* set by the PSP USB stack (Sony) */
#define PDUSB_PID 0x5044              /* "PD"; usbproxy.py looks for this */

#define PDUSB_STARTED    1
#define PDUSB_CABLE      2            /* cable plugged in */
#define PDUSB_CONFIGURED 4            /* a PC driver (usbproxy) opened us */

#define PDUSB_ERR_NOT_CONNECTED (-1)
#define PDUSB_ERR_TIMEOUT       (-2)
#define PDUSB_ERR_IO            (-3)
#define PDUSB_ERR_ARG           (-4)

int pdusbStart(void);
int pdusbStop(void);
int pdusbState(int *generation);
int pdusbRead(void *buf, int len, int timeout_us);
int pdusbWrite(const void *buf, int len);

#endif
