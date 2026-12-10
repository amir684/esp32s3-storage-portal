// ============================================================================
//  PC link - USB mass storage over the native USB port, two drives (LUNs):
//    LUN 0 = eMMC chip       (appears when the chip answers)
//    LUN 1 = internal flash  (FAT on wear levelling)
// ============================================================================
#include "pc_link.h"
#include "emmc.h"
#include "flash_disk.h"
#include "event_log.h"
#include "config.h"

#include <Preferences.h>
#include "USB.h"
#include "USBMSC.h"

namespace PcLink {

static bool s_pc = false;
static USBMSC *s_mscE = nullptr, *s_mscF = nullptr;
static volatile bool s_started = false;
static volatile bool s_ejE = false, s_ejF = false;
static volatile bool s_emmcLive = false;
static volatile uint32_t s_lastIo = 0;
static volatile bool s_wasMounted = false;

void loadMode() {
  Preferences p;
  p.begin("pclink", true);
  s_pc = p.getBool("usbpc", false);
  p.end();
  Emmc::setPcMode(s_pc);
}

bool usbPcMode() { return s_pc; }

bool requestMode(bool pc) {
  Preferences p;
  p.begin("pclink", false);
  p.putBool("usbpc", pc);
  p.end();
  EventLog::add(2, pc ? "USB port -> PC mode (eMMC + internal flash as USB drives) after reboot"
                      : "USB port -> host mode (flash drive) after reboot");
  return true;
}

// ---- TinyUSB callbacks (run in the "usbd" task) ----
static int32_t eRead(uint32_t lba, uint32_t off, void *buf, uint32_t size) {
  if (!Emmc::rawRead(lba + off / 512, buf, size / 512)) return -1;
  s_lastIo = millis();
  return size;
}
static int32_t eWrite(uint32_t lba, uint32_t off, uint8_t *buf, uint32_t size) {
  if (!Emmc::rawWrite(lba + off / 512, buf, size / 512)) return -1;
  s_lastIo = millis();
  return size;
}
[[maybe_unused]] static int32_t fRead(uint32_t lba, uint32_t off, void *buf, uint32_t size) {
  if (!FlashDisk::rawRead(lba + off / 512, buf, size / 512)) return -1;
  s_lastIo = millis();
  return size;
}
[[maybe_unused]] static int32_t fWrite(uint32_t lba, uint32_t off, uint8_t *buf, uint32_t size) {
  if (!FlashDisk::rawWrite(lba + off / 512, buf, size / 512)) return -1;
  s_lastIo = millis();
  return size;
}
static bool eStartStop(uint8_t, bool start, bool loadEject) {
  if (loadEject) {
    s_ejE = !start;
    EventLog::add(1, start ? "PC: eMMC loaded" : "PC ejected the eMMC");
  }
  return true;
}
[[maybe_unused]] static bool fStartStop(uint8_t, bool start, bool loadEject) {
  if (loadEject) {
    s_ejF = !start;
    EventLog::add(1, start ? "PC: internal flash loaded" : "PC ejected the internal flash");
  }
  return true;
}

static void startTask(void *) {
  // give the eMMC a few seconds to answer so both drives show up together
  for (int i = 0; i < 40 && !Emmc::rawReady(); i++) delay(100);

  // LUN 0: eMMC (present now, or later when the chip answers)
  s_mscE = new USBMSC();
  s_mscE->vendorID("ESP32S3");
  s_mscE->productID("eMMC");
  s_mscE->productRevision("2.2");
  s_mscE->onRead(eRead);
  s_mscE->onWrite(eWrite);
  s_mscE->onStartStop(eStartStop);
  s_mscE->isWritable(true);
  s_emmcLive = Emmc::rawReady();
  s_mscE->begin(s_emmcLive ? Emmc::rawSectors() : 1, 512);
  s_mscE->mediaPresent(s_emmcLive);

  // LUN 1: internal flash (only in the "pcflash" build, where the flash is FAT)
#if FLASH_PC_DRIVE
  s_mscF = new USBMSC();
  s_mscF->vendorID("ESP32S3");
  s_mscF->productID("Internal Flash");
  s_mscF->productRevision("2.2");
  s_mscF->onRead(fRead);
  s_mscF->onWrite(fWrite);
  s_mscF->onStartStop(fStartStop);
  s_mscF->isWritable(true);
  bool fOk = FlashDisk::rawReady();
  s_mscF->begin(fOk ? FlashDisk::rawSectors() : 1, 512);
  s_mscF->mediaPresent(fOk);
#else
  bool fOk = false;
#endif

  USB.productName("ESP32-S3 Storage");
  USB.manufacturerName("ESP Storage Portal");
  s_started = USB.begin();
  if (s_started)
    EventLog::add(1, "USB drives active: eMMC %s, internal flash %s - connect the USB port to the PC",
                  s_emmcLive ? "ready" : "waiting", fOk ? "ready" : "unavailable");
  else
    EventLog::add(3, "USB device start failed");

  for (;;) {
    if (!s_emmcLive && Emmc::rawReady()) {  // chip answered later: insert the "media"
      s_mscE->begin(Emmc::rawSectors(), 512);
      s_mscE->mediaPresent(true);
      s_emmcLive = true;
      EventLog::add(1, "eMMC now available to the PC");
    }
    bool m = s_started && (bool)USB;
    if (m != s_wasMounted) {
      s_wasMounted = m;
      if (m) s_ejE = s_ejF = false;
      EventLog::add(1, m ? "PC connected - the drives appear in Explorer" : "PC disconnected");
    }
    delay(300);
  }
}

void begin() {
  if (!s_pc) return;
  xTaskCreatePinnedToCore(startTask, "pclink", 4096, nullptr, 2, nullptr, 1);
}

void statusJson(JsonObject o) {
  o["mode"] = s_pc ? "pc" : "host";
  o["started"] = (bool)s_started;
  o["pcConnected"] = s_started && (bool)USB;
  o["ejected"] = (bool)s_ejE;
  o["chipReady"] = Emmc::rawReady();
  o["sectors"] = Emmc::rawSectors();
  o["flashReady"] = FlashDisk::rawReady();
  o["flashSectors"] = FlashDisk::rawSectors();
  o["flashEjected"] = (bool)s_ejF;
  o["flashLun"] = (bool)FLASH_PC_DRIVE;
  o["idleMs"] = s_lastIo ? millis() - s_lastIo : 0xFFFFFFFF;
}

}  // namespace PcLink
