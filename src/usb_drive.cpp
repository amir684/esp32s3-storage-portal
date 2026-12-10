#include "usb_drive.h"
#include "config.h"
#include "event_log.h"
#include "status_led.h"
#include "storage.h"

#include <vfs_api.h>
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

extern "C" {
#include "usb/usb_host.h"
#include "usb/msc_host.h"
#include "usb/msc_host_vfs.h"
#include "esp_vfs_fat.h"
}

// ----------------------------------------------------------------------------
//  Activity hook - called by the (patched) MSC diskio driver for every
//  physical sector transfer. Must be fast.
// ----------------------------------------------------------------------------
static volatile uint64_t s_rdBytes = 0, s_wrBytes = 0;
static volatile uint32_t s_rdOps = 0, s_wrOps = 0;

extern "C" void usb_msc_activity_hook(bool is_write, uint32_t bytes) {
  if (is_write) {
    s_wrBytes += bytes;
    s_wrOps++;
  } else {
    s_rdBytes += bytes;
    s_rdOps++;
  }
  StatusLed::activity(is_write);
}

namespace UsbDrive {

// Arduino FS wrapper around the VFS mount point (same trick as SD / FFat)
class UsbFS : public fs::FS {
 public:
  UsbFS() : fs::FS(fs::FSImplPtr(new VFSImpl())) {}
  void setMountPoint(const char *mp) { _impl->mountpoint(mp); }
};
static UsbFS s_fs;

enum class Cmd : uint8_t { CONNECTED, DISCONNECTED, EJECT, MOUNT, FORMAT, RESCAN };
struct Msg {
  Cmd cmd;
  uint8_t address;
  msc_host_device_handle_t handle;
};

static QueueHandle_t s_queue;
static SemaphoreHandle_t s_infoMtx;
static msc_host_device_handle_t s_dev = nullptr;
static uint8_t s_devAddr = 0;
static msc_host_vfs_handle_t s_vfs = nullptr;
static Info s_info = {};
static volatile bool s_dirty = false;
static char s_formatLabel[12] = "ESP32USB";
static float s_rKBs = 0, s_wKBs = 0;

const char *statusName(Status s) {
  switch (s) {
    case Status::NO_DEVICE: return "no_device";
    case Status::CONNECTING: return "connecting";
    case Status::MOUNTED: return "mounted";
    case Status::EJECTED: return "ejected";
    case Status::FORMATTING: return "formatting";
    default: return "error";
  }
}

static void setStatus(Status st, const char *err = nullptr) {
  xSemaphoreTake(s_infoMtx, portMAX_DELAY);
  s_info.status = st;
  if (err) strlcpy(s_info.error, err, sizeof(s_info.error));
  else if (st != Status::ERROR) s_info.error[0] = 0;
  xSemaphoreGive(s_infoMtx);

  Storage::refreshLedState();  // combined state of USB + eMMC
}

// UTF-16 (stored in wchar_t) -> UTF-8
static void wideToUtf8(const wchar_t *src, size_t n, char *dst, size_t dstLen) {
  size_t o = 0;
  for (size_t i = 0; i < n && src[i]; i++) {
    uint32_t c = (uint32_t)src[i];
    if (c < 0x80) {
      if (o + 1 >= dstLen) break;
      dst[o++] = (char)c;
    } else if (c < 0x800) {
      if (o + 2 >= dstLen) break;
      dst[o++] = 0xC0 | (c >> 6);
      dst[o++] = 0x80 | (c & 0x3F);
    } else {
      if (o + 3 >= dstLen) break;
      dst[o++] = 0xE0 | (c >> 12);
      dst[o++] = 0x80 | ((c >> 6) & 0x3F);
      dst[o++] = 0x80 | (c & 0x3F);
    }
  }
  dst[o] = 0;
  // trim trailing spaces (many drives pad descriptors)
  while (o > 0 && dst[o - 1] == ' ') dst[--o] = 0;
}

static void refreshSpace() {
  if (!s_vfs) return;
  uint64_t total = 0, freeB = 0;
  if (esp_vfs_fat_info(USB_MOUNT_POINT, &total, &freeB) == ESP_OK) {
    xSemaphoreTake(s_infoMtx, portMAX_DELAY);
    s_info.total = total;
    s_info.freeBytes = freeB;
    xSemaphoreGive(s_infoMtx);
    if (total) StatusLed::setUsagePercent(100.0f * (total - freeB) / total);
  }
}

static bool doMount() {
  if (!s_dev) return false;
  esp_vfs_fat_mount_config_t mc = {};
  mc.format_if_mount_failed = false;
  mc.max_files = USB_MAX_OPEN_FILES;
  mc.allocation_unit_size = 32 * 1024;

  esp_err_t err = msc_host_vfs_register(s_dev, USB_MOUNT_POINT, &mc, &s_vfs);
  if (err != ESP_OK) {
    s_vfs = nullptr;
    char e[80];
    snprintf(e, sizeof(e), "Mount failed (0x%x) - not FAT/FAT32? (exFAT/NTFS unsupported)", err);
    setStatus(Status::ERROR, e);
    EventLog::add(3, "%s", e);
    return false;
  }
  s_fs.setMountPoint(USB_MOUNT_POINT);

  char label[16] = "";
  msc_host_vfs_get_label(s_vfs, label, sizeof(label));
  int t = msc_host_vfs_get_fs_type(s_vfs);
  const char *ft = t == 1 ? "FAT12" : t == 2 ? "FAT16" : t == 3 ? "FAT32" : t == 4 ? "exFAT" : "?";

  xSemaphoreTake(s_infoMtx, portMAX_DELAY);
  strlcpy(s_info.label, label, sizeof(s_info.label));
  strlcpy(s_info.fsType, ft, sizeof(s_info.fsType));
  s_info.mountCount++;
  xSemaphoreGive(s_infoMtx);

  refreshSpace();
  setStatus(Status::MOUNTED);
  StatusLed::playFx(StatusLed::Fx::CONNECT);
  EventLog::add(1, "Drive mounted: %s [%s] %s", label[0] ? label : "(no label)", ft, s_info.product);
  return true;
}

static void doUnmount() {
  if (s_vfs) {
    s_fs.setMountPoint(nullptr);
    msc_host_vfs_unregister(s_vfs);
    s_vfs = nullptr;
  }
}

static void handleConnected(uint8_t addr) {
  setStatus(Status::CONNECTING);
  EventLog::add(0, "USB mass storage detected (addr %u)", addr);

  esp_err_t err = msc_host_install_device(addr, &s_dev);
  if (err != ESP_OK) {
    s_dev = nullptr;
    s_devAddr = 0;
    char e[64];
    snprintf(e, sizeof(e), "Device install failed (0x%x)", err);
    setStatus(Status::ERROR, e);
    EventLog::add(3, "%s", e);
    return;
  }

  msc_host_device_info_t di;
  if (msc_host_get_device_info(s_dev, &di) == ESP_OK) {
    xSemaphoreTake(s_infoMtx, portMAX_DELAY);
    s_info.vid = di.idVendor;
    s_info.pid = di.idProduct;
    s_info.sectorCount = di.sector_count;
    s_info.sectorSize = di.sector_size;
    s_info.capacity = (uint64_t)di.sector_count * di.sector_size;
    wideToUtf8(di.iManufacturer, MSC_STR_DESC_SIZE, s_info.manufacturer, sizeof(s_info.manufacturer));
    wideToUtf8(di.iProduct, MSC_STR_DESC_SIZE, s_info.product, sizeof(s_info.product));
    wideToUtf8(di.iSerialNumber, MSC_STR_DESC_SIZE, s_info.serial, sizeof(s_info.serial));
    s_info.connectedAt = millis();
    xSemaphoreGive(s_infoMtx);
    s_devAddr = addr;
    EventLog::add(0, "%s %s  VID:PID=%04X:%04X  %.2f GB", s_info.manufacturer, s_info.product, di.idVendor,
                  di.idProduct, s_info.capacity / 1e9);
  }
  doMount();
}

static uint8_t s_recoverLeft = 3;  // recovery attempts left (re-armed on every disconnect)

static void handleDisconnected() {
  doUnmount();
  if (s_dev) {
    esp_err_t err = msc_host_uninstall_device(s_dev);
    if (err != ESP_OK) EventLog::add(3, "USB device release failed (0x%x) - auto-recovery armed", err);
    s_dev = nullptr;
  }
  s_recoverLeft = 3;
  s_devAddr = 0;
  xSemaphoreTake(s_infoMtx, portMAX_DELAY);
  uint32_t mc = s_info.mountCount;
  memset(&s_info, 0, sizeof(s_info));
  s_info.mountCount = mc;
  xSemaphoreGive(s_infoMtx);
  setStatus(Status::NO_DEVICE);
  StatusLed::playFx(StatusLed::Fx::DISCONNECT);
  EventLog::add(2, "USB drive disconnected");
}

static void handleFormat() {
  if (!s_dev) return;
  setStatus(Status::FORMATTING);
  EventLog::add(2, "Formatting drive as FAT32, label '%s'...", s_formatLabel);
  doUnmount();
  uint32_t t0 = millis();
  esp_err_t err = msc_host_vfs_format_device(s_dev, 32 * 1024);
  if (err != ESP_OK) {
    setStatus(Status::ERROR, "Format failed");
    EventLog::add(3, "Format failed (0x%x)", err);
    return;
  }
  EventLog::add(1, "Format finished in %.1f s", (millis() - t0) / 1000.0f);
  if (doMount()) {
    if (s_formatLabel[0]) msc_host_vfs_set_label(s_vfs, s_formatLabel);
    char label[16] = "";
    msc_host_vfs_get_label(s_vfs, label, sizeof(label));
    xSemaphoreTake(s_infoMtx, portMAX_DELAY);
    strlcpy(s_info.label, label, sizeof(s_info.label));
    xSemaphoreGive(s_infoMtx);
    StatusLed::playFx(StatusLed::Fx::CELEBRATE);
  }
}

// MSC driver callback (runs in the MSC background task) -> forward to our task
static void mscEventCb(const msc_host_event_t *event, void *) {
  Msg m = {};
  if (event->event == msc_host_event_t::MSC_DEVICE_CONNECTED) {
    m.cmd = Cmd::CONNECTED;
    m.address = event->device.address;
  } else {
    m.cmd = Cmd::DISCONNECTED;
    m.handle = event->device.handle;
  }
  xQueueSend(s_queue, &m, 0);
}

// USB Host library daemon task
static void usbLibTask(void *arg) {
  usb_host_config_t cfg = {};
  cfg.skip_phy_setup = false;
  cfg.intr_flags = ESP_INTR_FLAG_LEVEL1;
  esp_err_t err = usb_host_install(&cfg);
  if (err != ESP_OK) {
    EventLog::add(3, "usb_host_install failed (0x%x)", err);
    setStatus(Status::ERROR, "USB host install failed");
  }
  xTaskNotifyGive((TaskHandle_t)arg);

  for (;;) {
    uint32_t flags = 0;
    usb_host_lib_handle_events(portMAX_DELAY, &flags);
    if (flags & USB_HOST_LIB_EVENT_FLAGS_NO_CLIENTS) usb_host_device_free_all();
  }
}

// "Software re-plug": switch the root port off and on again. The host then
// re-detects the device, resets the bus and enumerates it from scratch.
// Fixes drives that were powered together with the ESP and failed the first
// enumeration (they would otherwise need a physical unplug/replug).
static void rescanPort(const char *why, bool showStatus) {
  if (s_dev) return;  // a drive is already installed - nothing to do
  EventLog::add(showStatus ? 2 : 0, "USB re-scan (%s): cycling the root port", why);
  if (showStatus) setStatus(Status::CONNECTING);
  usb_host_device_free_all();  // drop stale devices nobody holds open any more
  usb_host_lib_set_root_port_power(false);
  vTaskDelay(pdMS_TO_TICKS(400));
  usb_host_lib_set_root_port_power(true);
  // give the port time to debounce + enumerate (CONNECTED arrives via the queue)
  vTaskDelay(pdMS_TO_TICKS(1500));
  if (!s_dev) {
    // maybe it enumerated but the event raced the client again
    msc_host_scan_connected();
  }
  vTaskDelay(pdMS_TO_TICKS(100));
  if (showStatus && !s_dev && uxQueueMessagesWaiting(s_queue) == 0) {
    setStatus(Status::NO_DEVICE);
    EventLog::add(2, "No USB drive found after re-scan");
  }
}

// Runs every few seconds while no drive is installed.
//  1. A device is enumerated but nobody picked it up (its "new device" event was
//     lost) -> report it now.
//  2. Still nothing although the host lists a device (stale device left over from
//     a yanked drive, it blocks the port) -> free it and re-plug the port in
//     software. Limited to a few attempts after each disconnect so a non-MSC
//     device (keyboard, hub...) doesn't make us cycle the port forever.
static void recoveryCheck() {
  if (s_dev) return;
  usb_host_lib_info_t li;
  if (s_recoverLeft == 0) return;
  if (usb_host_lib_info(&li) != ESP_OK || li.num_devices == 0) return;
  s_recoverLeft--;
  if (msc_host_scan_connected() > 0) {
    EventLog::add(2, "USB: picked up a drive whose connect event was missed");
    return;
  }
  EventLog::add(2, "USB: stale device on the port - freeing it and re-plugging (%u left)", s_recoverLeft);
  usb_host_device_free_all();
  rescanPort("recovery", false);
}

// Application task: install/mount/unmount (never inside the driver callback)
static void appTask(void *) {
  xTaskCreatePinnedToCore(usbLibTask, "usb_lib", 4096, xTaskGetCurrentTaskHandle(), 5, nullptr, 0);
  ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(3000));

  msc_host_driver_config_t mc = {};
  mc.create_backround_task = true;
  mc.task_priority = 5;
  mc.stack_size = 4096;
  mc.core_id = 0;
  mc.callback = mscEventCb;
  esp_err_t err = msc_host_install(&mc);
  if (err != ESP_OK) {
    EventLog::add(3, "msc_host_install failed (0x%x)", err);
    setStatus(Status::ERROR, "MSC driver install failed");
  } else {
    EventLog::add(0, "USB Host ready - waiting for a flash drive on the USB-OTG port");
    setStatus(Status::NO_DEVICE);
    // a drive that was already plugged in at boot may have enumerated before
    // the MSC client existed -> its "new device" event was lost. Pick it up now.
    if (msc_host_scan_connected() > 0) EventLog::add(0, "Drive was already connected at boot");
  }

  // Boot-time auto recovery: if no drive appeared, re-plug the port in
  // software a few times (drive may have been powered before the host was ready)
  static const uint32_t retryAt[] = {3000, 7000, 13000};
  uint8_t retry = 0;
  const uint32_t t0 = millis();

  Msg m;
  for (;;) {
    // while no drive is installed, wake up every 3 s for the recovery check
    TickType_t wait = s_dev ? portMAX_DELAY : pdMS_TO_TICKS(3000);
    if (retry < 3) {
      int32_t left = (int32_t)(retryAt[retry] - (millis() - t0));
      wait = left > 0 ? pdMS_TO_TICKS(left) : 0;
    }
    if (xQueueReceive(s_queue, &m, wait) != pdTRUE) {
      if (retry >= 3) {
        recoveryCheck();
      } else {
        retry++;
        if (s_dev) {
          retry = 3;  // drive is here - stop retrying
        } else {
          char why[24];
          snprintf(why, sizeof(why), "boot attempt %u/3", retry);
          rescanPort(why, false);
        }
      }
      continue;
    }
    switch (m.cmd) {
      case Cmd::CONNECTED:
        if (s_dev && m.address == s_devAddr) break;  // duplicate report (scan + event)
        if (s_dev) handleDisconnected();             // only one drive supported
        handleConnected(m.address);
        retry = 3;
        break;
      case Cmd::RESCAN: rescanPort("requested from web", true); break;
      case Cmd::DISCONNECTED: handleDisconnected(); break;
      case Cmd::EJECT:
        if (s_vfs) {
          doUnmount();
          setStatus(Status::EJECTED);
          EventLog::add(1, "Drive ejected safely - you can unplug it");
        }
        break;
      case Cmd::MOUNT:
        if (s_dev && !s_vfs) doMount();
        break;
      case Cmd::FORMAT: handleFormat(); break;
    }
  }
}

void begin(bool hostEnabled) {
  s_queue = xQueueCreate(8, sizeof(Msg));
  s_infoMtx = xSemaphoreCreateMutex();
  s_info.status = Status::NO_DEVICE;
  if (!hostEnabled) {
    EventLog::add(2, "USB host disabled - the USB port is connected to the PC as a drive");
    return;
  }
  xTaskCreatePinnedToCore(appTask, "usb_app", 6144, nullptr, 4, nullptr, 1);
}

bool mounted() { return s_vfs != nullptr; }

Info info() {
  Info i;
  xSemaphoreTake(s_infoMtx, portMAX_DELAY);
  i = s_info;
  xSemaphoreGive(s_infoMtx);
  return i;
}

Stats stats() {
  Stats s;
  s.readBytes = s_rdBytes;
  s.writeBytes = s_wrBytes;
  s.readOps = s_rdOps;
  s.writeOps = s_wrOps;
  s.readKBs = s_rKBs;
  s.writeKBs = s_wKBs;
  return s;
}

void markDirty() { s_dirty = true; }

void sample() {
  static uint64_t lr = 0, lw = 0;
  static uint32_t lt = 0;
  static uint32_t lastSpace = 0;
  uint32_t now = millis();
  uint64_t r = s_rdBytes, w = s_wrBytes;
  if (lt) {
    float dt = (now - lt) / 1000.0f;
    if (dt > 0) {
      s_rKBs = (r - lr) / 1024.0f / dt;
      s_wKBs = (w - lw) / 1024.0f / dt;
    }
  }
  if (w != lw) s_dirty = true;
  lr = r;
  lw = w;
  lt = now;
  // refresh free space at most every 4 s, only when something was written
  if (s_dirty && mounted() && !Storage::speedRunning() && now - lastSpace > 4000) {
    s_dirty = false;
    lastSpace = now;
    refreshSpace();
  }
}

fs::FS &fs() { return s_fs; }
const char *fatDrive() { return s_vfs ? msc_host_vfs_get_drive(s_vfs) : nullptr; }

String realPath(const String &p) {
  String r = USB_MOUNT_POINT;
  if (!p.startsWith("/")) r += "/";
  r += p;
  return r;
}

static bool post(Cmd c) {
  Msg m = {};
  m.cmd = c;
  return xQueueSend(s_queue, &m, 0) == pdTRUE;
}
bool requestRescan() { return !s_dev && post(Cmd::RESCAN); }
bool requestEject() { return s_vfs && post(Cmd::EJECT); }
bool requestMount() { return s_dev && !s_vfs && post(Cmd::MOUNT); }
bool requestFormat(const char *label) {
  if (!s_dev || Storage::speedRunning()) return false;
  strlcpy(s_formatLabel, label && *label ? label : "ESP32USB", sizeof(s_formatLabel));
  for (char *p = s_formatLabel; *p; p++) *p = toupper(*p);
  return post(Cmd::FORMAT);
}

bool setLabel(const char *label) {
  if (!s_vfs) return false;
  char l[12];
  strlcpy(l, label, sizeof(l));
  for (char *p = l; *p; p++) *p = toupper(*p);
  if (msc_host_vfs_set_label(s_vfs, l) != ESP_OK) return false;
  xSemaphoreTake(s_infoMtx, portMAX_DELAY);
  strlcpy(s_info.label, l, sizeof(s_info.label));
  xSemaphoreGive(s_infoMtx);
  EventLog::add(1, "Volume label set to '%s'", l);
  return true;
}

bool removeRecursive(const String &path) {
  String rp = realPath(path);
  struct stat st;
  if (stat(rp.c_str(), &st) != 0) return false;
  if (!S_ISDIR(st.st_mode)) return unlink(rp.c_str()) == 0;
  DIR *d = opendir(rp.c_str());
  if (!d) return false;
  struct dirent *e;
  bool ok = true;
  std::vector<String> children;
  while ((e = readdir(d)) != nullptr) {
    if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
    children.push_back(path + (path.endsWith("/") ? "" : "/") + e->d_name);
  }
  closedir(d);
  for (auto &c : children) ok &= removeRecursive(c);
  ok &= rmdir(rp.c_str()) == 0;
  return ok;
}

}  // namespace UsbDrive
