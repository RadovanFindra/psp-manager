/*
 * pspdl_usb.prx - kernel USB driver for PSP Downloader.
 *
 * Makes the PSP show up on the PC as a vendor-specific USB device with one
 * bulk IN and one bulk OUT endpoint, and gives the (user mode) app a plain
 * byte pipe to usbproxy.py on the PC: pdusbWrite() sends, pdusbRead()
 * receives. The framing on top of it lives in the app.
 *
 * Received data is collected by a thread into a ring buffer, so a read with
 * a timeout never leaves a USB request half done; when the ring is full no
 * new request is queued and the host simply waits (USB NAK).
 *
 * The descriptor setup follows PSPLINK's usbhostfs (BSD licence,
 * (c) 2006 James F, https://github.com/pspdev/psplinkusb).
 */
#include <pspkernel.h>
#include <pspsdk.h>
#include <pspusb.h>
#include <pspusbbus.h>
#include <string.h>

#include "pdusb.h"

PSP_MODULE_INFO("PSPDL_USB", PSP_MODULE_KERNEL, 1, 0);

#define RX_CHUNK (32 * 1024)          /* one bulk OUT request */
#define TX_CHUNK (32 * 1024)          /* one bulk IN request */
#define RING_SIZE (128 * 1024)        /* received, not yet read by the app */
#define TX_TIMEOUT_US (5 * 1000 * 1000)

enum {                                /* g_event bits */
    EV_ATTACH = 1, EV_DETACH = 2, EV_RX_DONE = 4, EV_TX_DONE = 8,
    EV_RX_DATA = 16,                  /* ring got data (or the link went down) */
    EV_RX_SPACE = 32,                 /* app read from a full ring */
    EV_STOP = 64,
};

static SceUID g_event = -1, g_thid = -1, g_txsema = -1;
static volatile int g_connected;      /* host configured the device */
static volatile int g_generation;     /* bumped on every attach/detach */
static int g_started;                 /* pdusbStart() done */

static struct UsbdDeviceReq g_rx_req, g_tx_req;
static unsigned char g_rxbuf[RX_CHUNK] __attribute__((aligned(64)));
static unsigned char g_txbuf[TX_CHUNK] __attribute__((aligned(64)));
static unsigned char g_ring[RING_SIZE];
static volatile int g_ring_head, g_ring_count;   /* head = next byte to read */

/* ------------------------------------------------------------ descriptors */

static struct DeviceDescriptor devdesc_hi = {
    .bLength = 18, .bDescriptorType = 0x01, .bcdUSB = 0x200,
    .bDeviceClass = 0, .bDeviceSubClass = 0, .bDeviceProtocol = 0,
    .bMaxPacketSize = 64, .idVendor = 0, .idProduct = 0, .bcdDevice = 0x100,
    .iManufacturer = 0, .iProduct = 0, .iSerialNumber = 0, .bNumConfigurations = 1,
};
static struct ConfigDescriptor confdesc_hi = {
    .bLength = 9, .bDescriptorType = 2, .wTotalLength = 9 + 9 + 2 * 7,
    .bNumInterfaces = 1, .bConfigurationValue = 1, .iConfiguration = 0,
    .bmAttributes = 0xC0, .bMaxPower = 0,
};
static struct InterfaceDescriptor interdesc_hi = {
    .bLength = 9, .bDescriptorType = 4, .bInterfaceNumber = 0, .bAlternateSetting = 0,
    .bNumEndpoints = 2, .bInterfaceClass = 0xFF, .bInterfaceSubClass = 0x50,
    .bInterfaceProtocol = 0x44, .iInterface = 1,
};
static struct EndpointDescriptor endpdesc_hi[2] = {
    { .bLength = 7, .bDescriptorType = 5, .bEndpointAddress = 0x81, .bmAttributes = 2,
      .wMaxPacketSize = 512, .bInterval = 0 },
    { .bLength = 7, .bDescriptorType = 5, .bEndpointAddress = 0x02, .bmAttributes = 2,
      .wMaxPacketSize = 512, .bInterval = 0 },
};
static struct DeviceDescriptor devdesc_full;
static struct ConfigDescriptor confdesc_full;
static struct InterfaceDescriptor interdesc_full;
static struct EndpointDescriptor endpdesc_full[2];

static unsigned char strp[] = { 0x8, 0x3, '<', 0, '>', 0, 0, 0 };

static struct UsbEndpoint endp[3] = { { 0, 0, 0 }, { 1, 0, 0 }, { 2, 0, 0 } };
static struct UsbInterface intp = { 0xFFFFFFFF, 0, 1 };
static struct UsbData usbdata[2];

static void fill_usbdata(struct UsbData *d, struct DeviceDescriptor *dev, struct ConfigDescriptor *conf,
                         struct InterfaceDescriptor *inter, struct EndpointDescriptor *ep)
{
    memset(d, 0, sizeof *d);
    memcpy(d->devdesc, dev, sizeof *dev);
    d->config.pconfdesc = &d->confdesc;
    d->config.pinterfaces = &d->interfaces;
    d->config.pinterdesc = &d->interdesc;
    d->config.pendp = d->endp;
    memcpy(d->confdesc.desc, conf, sizeof *conf);
    d->confdesc.pinterfaces = &d->interfaces;
    d->interfaces.pinterdesc[0] = &d->interdesc;
    d->interfaces.intcount = 1;
    memcpy(d->interdesc.desc, inter, sizeof *inter);
    d->interdesc.pendp = d->endp;
    memcpy(d->endp[0].desc, &ep[0], sizeof ep[0]);
    memcpy(d->endp[1].desc, &ep[1], sizeof ep[1]);
}

/* -------------------------------------------------------------- callbacks */

static int usb_request(int a1, int a2, struct DeviceRequest *req) { return 0; }
static int func28(int a1, int a2, int a3) { return 0; }

static int usb_attach(int speed, void *a2, void *a3)
{
    sceKernelSetEventFlag(g_event, EV_ATTACH);
    return 0;
}

static int usb_detach(int a1, int a2, int a3)
{
    sceKernelSetEventFlag(g_event, EV_DETACH);
    return 0;
}

static int rx_done(struct UsbdDeviceReq *req, int a2, int a3)
{
    sceKernelSetEventFlag(g_event, EV_RX_DONE);
    return 0;
}

static int tx_done(struct UsbdDeviceReq *req, int a2, int a3)
{
    sceKernelSetEventFlag(g_event, EV_TX_DONE);
    return 0;
}

/* ------------------------------------------------------------ rx thread */

static void ring_reset(void)
{
    int intr = sceKernelCpuSuspendIntr();
    g_ring_head = g_ring_count = 0;
    sceKernelCpuResumeIntr(intr);
}

static void ring_put(const unsigned char *src, int n)
{
    int tail = (g_ring_head + g_ring_count) % RING_SIZE;
    int first = RING_SIZE - tail < n ? RING_SIZE - tail : n;
    memcpy(g_ring + tail, src, first);
    memcpy(g_ring, src + first, n - first);
    int intr = sceKernelCpuSuspendIntr();
    g_ring_count += n;
    sceKernelCpuResumeIntr(intr);
}

static int queue_rx(void)
{
    sceKernelDcacheInvalidateRange(g_rxbuf, sizeof g_rxbuf);
    memset(&g_rx_req, 0, sizeof g_rx_req);
    g_rx_req.endp = &endp[2];
    g_rx_req.data = g_rxbuf;
    g_rx_req.size = RX_CHUNK;
    g_rx_req.func = rx_done;
    sceKernelClearEventFlag(g_event, ~EV_RX_DONE);
    return sceUsbbdReqRecv(&g_rx_req);
}

static int rx_thread(SceSize args, void *argp)
{
    int rx_pending = 0;
    for (;;) {
        /* keep one bulk OUT request queued while there is room for it */
        if (g_connected && !rx_pending && RING_SIZE - g_ring_count >= RX_CHUNK) {
            if (queue_rx() >= 0)
                rx_pending = 1;
            else
                sceKernelDelayThread(10 * 1000);
        }
        u32 bits = 0;
        SceUInt timeout = 100 * 1000;
        sceKernelWaitEventFlag(g_event, EV_ATTACH | EV_DETACH | EV_RX_DONE | EV_RX_SPACE | EV_STOP,
                               PSP_EVENT_WAITOR, &bits, &timeout);
        sceKernelClearEventFlag(g_event, ~(bits & (EV_ATTACH | EV_DETACH | EV_RX_DONE | EV_RX_SPACE)));
        if (bits & EV_STOP)
            break;
        if (bits & EV_DETACH) {
            g_connected = 0;
            g_generation++;
            if (rx_pending)
                sceUsbbdReqCancelAll(&endp[2]);
            rx_pending = 0;
            sceKernelSetEventFlag(g_event, EV_RX_DATA);       /* wake a waiting reader */
        }
        if (bits & EV_ATTACH) {
            if (rx_pending)
                sceUsbbdReqCancelAll(&endp[2]);
            rx_pending = 0;
            ring_reset();
            g_generation++;
            g_connected = 1;
        }
        if ((bits & EV_RX_DONE) && rx_pending) {
            rx_pending = 0;
            if (g_rx_req.retcode == 0 && g_rx_req.recvsize > 0 && g_rx_req.recvsize <= RX_CHUNK) {
                ring_put(g_rxbuf, g_rx_req.recvsize);
                sceKernelSetEventFlag(g_event, EV_RX_DATA);
            } else if (g_rx_req.retcode != 0) {
                sceKernelDelayThread(10 * 1000);              /* error or cancel: requeue later */
            }
        }
    }
    if (rx_pending)
        sceUsbbdReqCancelAll(&endp[2]);
    sceKernelExitDeleteThread(0);
    return 0;
}

/* ----------------------------------------------------- driver start/stop */

static int start_func(int size, void *p);
static int stop_func(int size, void *p);

static struct UsbDriver g_driver = {
    PDUSB_DRIVER_NAME, 3, endp, &intp,
    NULL, NULL, NULL, NULL,
    (struct StringDescriptor *)strp,
    usb_request, func28, usb_attach, usb_detach,
    0, start_func, stop_func, NULL,
};

static int start_func(int size, void *p)
{
    /* full speed: same descriptors, 64-byte packets */
    devdesc_full = devdesc_hi;
    confdesc_full = confdesc_hi;
    interdesc_full = interdesc_hi;
    endpdesc_full[0] = endpdesc_hi[0];
    endpdesc_full[1] = endpdesc_hi[1];
    endpdesc_full[0].wMaxPacketSize = endpdesc_full[1].wMaxPacketSize = 64;

    fill_usbdata(&usbdata[0], &devdesc_hi, &confdesc_hi, &interdesc_hi, endpdesc_hi);
    fill_usbdata(&usbdata[1], &devdesc_full, &confdesc_full, &interdesc_full, endpdesc_full);
    g_driver.devp_hi = usbdata[0].devdesc;
    g_driver.confp_hi = &usbdata[0].config;
    g_driver.devp = usbdata[1].devdesc;
    g_driver.confp = &usbdata[1].config;

    g_connected = 0;
    ring_reset();
    g_event = sceKernelCreateEventFlag("PdUsbEvent", 0x200, 0, NULL);
    g_txsema = sceKernelCreateSema("PdUsbTx", 0, 1, 1, NULL);
    if (g_event < 0 || g_txsema < 0)
        return -1;
    g_thid = sceKernelCreateThread("PdUsbRx", rx_thread, 10, 0x4000, 0, NULL);
    if (g_thid < 0 || sceKernelStartThread(g_thid, 0, NULL) < 0)
        return -1;
    return 0;
}

static int stop_func(int size, void *p)
{
    g_connected = 0;
    if (g_thid >= 0) {
        sceKernelSetEventFlag(g_event, EV_STOP);
        SceUInt timeout = 500 * 1000;
        if (sceKernelWaitThreadEnd(g_thid, &timeout) < 0)
            sceKernelTerminateDeleteThread(g_thid);
        g_thid = -1;
    }
    if (g_event >= 0)
        sceKernelDeleteEventFlag(g_event);
    if (g_txsema >= 0)
        sceKernelDeleteSema(g_txsema);
    g_event = g_txsema = -1;
    return 0;
}

/* ------------------------------------------------------ exports (user) */

int pdusbStart(void)
{
    int k1 = pspSdkSetK1(0);
    int r = sceUsbStart(PSP_USBBUS_DRIVERNAME, 0, 0);
    if (r >= 0 || r == (int)PSP_USB_ERROR_ALREADY_DONE) {
        r = sceUsbStart(PDUSB_DRIVER_NAME, 0, 0);
        if (r >= 0)
            r = sceUsbActivate(PDUSB_PID);
        if (r >= 0)
            g_started = 1;
    }
    pspSdkSetK1(k1);
    return r;
}

int pdusbStop(void)
{
    int k1 = pspSdkSetK1(0);
    if (g_started) {
        sceUsbDeactivate(PDUSB_PID);
        sceUsbStop(PDUSB_DRIVER_NAME, 0, 0);
        sceUsbStop(PSP_USBBUS_DRIVERNAME, 0, 0);
        g_started = 0;
    }
    pspSdkSetK1(k1);
    return 0;
}

/* PDUSB_* state bits; the generation lets the app notice a re-plug. */
int pdusbState(int *generation)
{
    int k1 = pspSdkSetK1(0);
    int st = 0;
    if (g_started)
        st |= PDUSB_STARTED;
    if (g_started && (sceUsbGetState() & PSP_USB_CABLE_CONNECTED))
        st |= PDUSB_CABLE;
    if (g_connected)
        st |= PDUSB_CONFIGURED;
    pspSdkSetK1(k1);
    if (generation && ((u32)generation & 0x80000000) == 0)
        *generation = g_generation;
    return st;
}

/* Up to len received bytes; 0 = nothing within timeout_us, <0 = not connected. */
int pdusbRead(void *buf, int len, int timeout_us)
{
    if (((u32)buf | (u32)(buf + len)) & 0x80000000 || len <= 0)
        return PDUSB_ERR_ARG;
    int k1 = pspSdkSetK1(0);
    int got = 0;
    for (;;) {
        if (g_ring_count > 0) {
            int n = g_ring_count < len ? g_ring_count : len;
            int first = RING_SIZE - g_ring_head < n ? RING_SIZE - g_ring_head : n;
            memcpy(buf, g_ring + g_ring_head, first);
            memcpy((char *)buf + first, g_ring, n - first);
            int intr = sceKernelCpuSuspendIntr();
            int was_full = RING_SIZE - g_ring_count < RX_CHUNK;
            g_ring_head = (g_ring_head + n) % RING_SIZE;
            g_ring_count -= n;
            sceKernelCpuResumeIntr(intr);
            if (was_full)
                sceKernelSetEventFlag(g_event, EV_RX_SPACE);
            got = n;
            break;
        }
        if (!g_connected) {
            got = PDUSB_ERR_NOT_CONNECTED;
            break;
        }
        u32 bits;
        SceUInt timeout = timeout_us > 0 ? timeout_us : 1;
        sceKernelClearEventFlag(g_event, ~EV_RX_DATA);
        if (g_ring_count > 0)
            continue;
        if (sceKernelWaitEventFlag(g_event, EV_RX_DATA, PSP_EVENT_WAITOR, &bits, &timeout) < 0)
            break;                                        /* timeout: got = 0 */
    }
    pspSdkSetK1(k1);
    return got;
}

/* Send all of buf; returns len, or <0 (not connected / host not reading). */
int pdusbWrite(const void *buf, int len)
{
    if (((u32)buf | (u32)(buf + len)) & 0x80000000 || len <= 0)
        return PDUSB_ERR_ARG;
    int k1 = pspSdkSetK1(0);
    int ret = len;
    if (sceKernelWaitSema(g_txsema, 1, NULL) < 0) {
        pspSdkSetK1(k1);
        return PDUSB_ERR_NOT_CONNECTED;
    }
    for (int done = 0; done < len; ) {
        if (!g_connected) {
            ret = PDUSB_ERR_NOT_CONNECTED;
            break;
        }
        int n = len - done < TX_CHUNK ? len - done : TX_CHUNK;
        memcpy(g_txbuf, (const char *)buf + done, n);
        sceKernelDcacheWritebackRange(g_txbuf, n);
        memset(&g_tx_req, 0, sizeof g_tx_req);
        g_tx_req.endp = &endp[1];
        g_tx_req.data = g_txbuf;
        g_tx_req.size = n;
        g_tx_req.func = tx_done;
        sceKernelClearEventFlag(g_event, ~EV_TX_DONE);
        if (sceUsbbdReqSend(&g_tx_req) < 0) {
            ret = PDUSB_ERR_IO;
            break;
        }
        u32 bits;
        SceUInt timeout = TX_TIMEOUT_US;
        if (sceKernelWaitEventFlag(g_event, EV_TX_DONE, PSP_EVENT_WAITOR | PSP_EVENT_WAITCLEAR,
                                   &bits, &timeout) < 0) {
            sceUsbbdReqCancelAll(&endp[1]);
            ret = PDUSB_ERR_TIMEOUT;
            break;
        }
        if (g_tx_req.retcode != 0 || g_tx_req.recvsize <= 0) {
            ret = PDUSB_ERR_IO;
            break;
        }
        done += g_tx_req.recvsize;
    }
    sceKernelSignalSema(g_txsema, 1);
    pspSdkSetK1(k1);
    return ret;
}

int module_start(SceSize args, void *argp)
{
    return sceUsbbdRegister(&g_driver) < 0 ? 1 : 0;
}

int module_stop(SceSize args, void *argp)
{
    pdusbStop();
    sceUsbbdUnregister(&g_driver);
    return 0;
}
