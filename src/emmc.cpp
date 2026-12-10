// ============================================================================
//  eMMC engine - ESP-IDF SDMMC host in 1-bit mode, FAT via esp_vfs_fat.
//  Wiring (BGA-153): CLK M6, CMD M5 (+10k), DAT0 A3 (+10k), VCC E6, VCCQ C6,
//  VSS E7, VSSQ C4, VDDi C2 (1uF to GND only).
// ============================================================================
#include "emmc.h"
#include "config.h"
#include "event_log.h"
#include "status_led.h"
#include "storage.h"

#include <vfs_api.h>
#include <Preferences.h>
#include "driver/sdmmc_host.h"
#include "sdmmc_cmd.h"
#include "sd_protocol_defs.h"
#include "esp_vfs_fat.h"
#include "esp_heap_caps.h"
extern "C" {
#include "diskio_impl.h"
#include "diskio_sdmmc.h"
}

namespace Emmc {

static const int FREQS[] = {400, 1000, 5000, 10000, 20000, 26000, 40000};

class EmmcFS : public fs::FS {
 public:
  EmmcFS() : fs::FS(fs::FSImplPtr(new VFSImpl())) { _impl->mountpoint(EMMC_MOUNT_POINT); }
};
static EmmcFS s_fs;

// ---- configuration (NVS "emmc") ----
static bool s_en = true;
static int s_clk = EMMC_DEF_CLK, s_cmd = EMMC_DEF_CMD, s_d0 = EMMC_DEF_D0, s_freq = EMMC_DEF_FREQ_KHZ;

// ---- state ----
static volatile State s_state = S_NONE;
static volatile bool s_busy = false;
static const char *s_jobName = "";
static char s_lastErr[160] = "";
static sdmmc_card_t *s_card = nullptr;  // valid while mounted
static volatile bool s_mounted = false;
static char s_drive[4] = "";
static uint32_t s_probeFails = 0;
static volatile bool s_dirty = true;
static uint64_t s_total = 0, s_free = 0;
static volatile uint64_t s_rdBytes = 0, s_wrBytes = 0;
static volatile uint32_t s_rdOps = 0, s_wrOps = 0;

// ---- PC (USB mass storage) mode ----
static bool s_pcMode = false;
static sdmmc_card_t s_raw;            // card handle kept open for raw access
static volatile bool s_rawOpen = false;
static uint8_t *s_bounce = nullptr;   // DMA-capable bounce buffer
static const uint32_t BOUNCE_SECT = 8; // 4KB = TinyUSB MSC buffer
static SemaphoreHandle_t s_rawMtx;

struct Info {
  bool valid = false, isMmc = false, ext = false;
  char name[9] = {0};
  int mfg = 0, oem = 0, rev = 0;
  uint32_t serial = 0;
  uint64_t bytes = 0;
  int realKhz = 0;
  uint8_t extRev = 0, preEol = 0, lifeA = 0, lifeB = 0, devType = 0, partCfg = 0;
  uint32_t bootKB = 0, rpmbKB = 0;
  uint8_t mdtMonth = 0;   // manufacturing date from the raw CID (0 = unknown)
  uint16_t mdtYear = 0;
};
static Info s_info;
static uint8_t s_ext[512];  // last EXT_CSD read (valid while s_info.ext)

static QueueHandle_t s_q;
struct Msg {
  Job j;
  int a, b, c;
};

// ---------------------------------------------------------------- helpers
bool validPin(int p) {
  return p == 1 || p == 2 || (p >= 4 && p <= 18) || p == 21 || (p >= 38 && p <= 42) || p == 47;
}

static const char *mfgName(int id) {
  switch (id) {
    case 0x15: return "Samsung";
    case 0x70: return "Kingston";
    case 0x13: case 0xFE: return "Micron";
    case 0x45: return "SanDisk";
    case 0x90: return "SK Hynix";
    case 0x11: return "Toshiba/Kioxia";
    case 0x9B: return "YMTC";
    case 0xD6: case 0x88: return "Foresee";
    default:   return "Unknown";
  }
}

static const char *emmcVer(uint8_t r) {
  switch (r) {
    case 0: return "4.0"; case 1: return "4.1"; case 2: return "4.2"; case 3: return "4.3";
    case 5: return "4.41"; case 6: return "4.5"; case 7: return "5.0"; case 8: return "5.1";
    default: return "?";
  }
}

static void setErr(esp_err_t e) {
  if (e == ESP_ERR_TIMEOUT)
    strlcpy(s_lastErr, "no answer - check VCC/VCCQ 3.3V, GND, CLK, CMD, chip orientation (A1)", sizeof(s_lastErr));
  else if (e == ESP_ERR_INVALID_CRC || e == ESP_ERR_INVALID_RESPONSE)
    strlcpy(s_lastErr, "chip answers but data is corrupted - shorten wires, add 10k pull-ups, lower the clock",
            sizeof(s_lastErr));
  else
    snprintf(s_lastErr, sizeof(s_lastErr), "error %s", esp_err_to_name(e));
}

static void setState(State st) {
  if (s_state == st) return;
  s_state = st;
  Storage::refreshLedState();
}

static sdmmc_host_t makeHost() {
  sdmmc_host_t h = SDMMC_HOST_DEFAULT();
  h.flags = SDMMC_HOST_FLAG_1BIT;  // 1-bit only, no DDR
  h.max_freq_khz = s_freq;
  return h;
}

static sdmmc_slot_config_t makeSlot() {
  sdmmc_slot_config_t s = SDMMC_SLOT_CONFIG_DEFAULT();
  s.width = 1;
  s.clk = (gpio_num_t)s_clk;
  s.cmd = (gpio_num_t)s_cmd;
  s.d0 = (gpio_num_t)s_d0;
  s.d1 = s.d2 = s.d3 = s.d4 = s.d5 = s.d6 = s.d7 = GPIO_NUM_NC;
  s.cd = SDMMC_SLOT_NO_CD;
  s.wp = SDMMC_SLOT_NO_WP;
  s.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;  // backup only - external 10k recommended
  return s;
}

// ---------------------------------------------------------------- diskio with activity hook
// Replaces the IDF sdmmc diskio after mounting so every sector transfer is
// counted (speed meters) and flashes the LED, like the USB driver hook.
static DSTATUS dioInit(unsigned char) { return 0; }
static DSTATUS dioStatus(unsigned char) { return 0; }
// Sector-level I/O errors: counted, and reported to the event log (which is
// also saved to the internal flash) - first 20 of each kind, then every 100th.
static volatile uint32_t s_rdErr = 0, s_wrErr = 0;
static void ioError(bool wr, uint32_t sector, unsigned count, esp_err_t e) {
  uint32_t n = wr ? ++s_wrErr : ++s_rdErr;
  if (n <= 20 || n % 100 == 0)
    EventLog::add(3, "eMMC %s error #%lu: sector %lu x%u - %s", wr ? "WRITE" : "READ", (unsigned long)n,
                  (unsigned long)sector, count, esp_err_to_name(e));
}

static DRESULT dioRead(unsigned char, unsigned char *buf, uint32_t sector, unsigned count) {
  sdmmc_card_t *c = s_card;
  if (!c) return RES_ERROR;
  esp_err_t e = sdmmc_read_sectors(c, buf, sector, count);
  if (e != ESP_OK) {
    ioError(false, sector, count, e);
    return RES_ERROR;
  }
  s_rdBytes += (uint64_t)count * c->csd.sector_size;
  s_rdOps++;
  StatusLed::driveActivity(1, false);
  return RES_OK;
}
static DRESULT dioWrite(unsigned char, const unsigned char *buf, uint32_t sector, unsigned count) {
  sdmmc_card_t *c = s_card;
  if (!c) return RES_ERROR;
  esp_err_t e = sdmmc_write_sectors(c, buf, sector, count);
  if (e != ESP_OK) {
    ioError(true, sector, count, e);
    return RES_ERROR;
  }
  s_wrBytes += (uint64_t)count * c->csd.sector_size;
  s_wrOps++;
  s_dirty = true;
  StatusLed::driveActivity(1, true);
  return RES_OK;
}
static DRESULT dioIoctl(unsigned char, unsigned char cmd, void *buf) {
  sdmmc_card_t *c = s_card;
  if (!c) return RES_ERROR;
  switch (cmd) {
    case CTRL_SYNC: return RES_OK;
    case GET_SECTOR_COUNT: *((DWORD *)buf) = c->csd.capacity; return RES_OK;
    case GET_SECTOR_SIZE: *((WORD *)buf) = c->csd.sector_size; return RES_OK;
    case CTRL_TRIM: return RES_OK;  // advisory - the eMMC controller manages wear itself
    default: return RES_ERROR;
  }
}
static const ff_diskio_impl_t s_dio = {dioInit, dioStatus, dioRead, dioWrite, dioIoctl};

// ---------------------------------------------------------------- EXT_CSD
static void readExtCsd(sdmmc_card_t *c) {
  s_info.ext = false;
  if (!c->is_mmc) return;
  uint8_t *b = (uint8_t *)heap_caps_aligned_alloc(64, 512, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
  if (!b) return;
  sdmmc_command_t cmd = {};
  cmd.opcode = MMC_SEND_EXT_CSD;
  cmd.flags = SCF_CMD_ADTC | SCF_RSP_R1 | SCF_CMD_READ;
  cmd.data = b;
  cmd.datalen = 512;
  cmd.buflen = 512;
  cmd.blklen = 512;
  cmd.timeout_ms = 1000;
  esp_err_t e = c->host.do_transaction(c->host.slot, &cmd);
  if (e == ESP_OK && cmd.error == ESP_OK) {
    memcpy(s_ext, b, sizeof(s_ext));
    s_info.ext = true;
    s_info.extRev = b[192];
    s_info.devType = b[196];
    s_info.partCfg = b[179];
    s_info.bootKB = b[226] * 128u;
    s_info.rpmbKB = b[168] * 128u;
    s_info.preEol = b[267];
    s_info.lifeA = b[268];
    s_info.lifeB = b[269];
  }
  heap_caps_free(b);
}

static void captureInfo(sdmmc_card_t *c) {
  s_info.valid = true;
  s_info.isMmc = c->is_mmc;
  int k = 0;  // CID name: printable ASCII only (some chips pad with control chars)
  for (int j = 0; j < 8 && c->cid.name[j]; j++)
    if (c->cid.name[j] >= 0x20 && c->cid.name[j] < 0x7F) s_info.name[k++] = c->cid.name[j];
  s_info.name[k] = 0;
  while (k > 0 && s_info.name[k - 1] == ' ') s_info.name[--k] = 0;
  s_info.mfg = c->cid.mfg_id;
  s_info.oem = c->cid.oem_id;
  s_info.rev = c->cid.revision;
  s_info.serial = (uint32_t)c->cid.serial;
  s_info.bytes = (uint64_t)c->csd.capacity * c->csd.sector_size;
  s_info.realKhz = c->real_freq_khz;
  readExtCsd(c);
  // Manufacturing date: IDF doesn't decode it for eMMC, take it from the raw CID.
  // MDT = month (high nibble) + year since 1997 (low nibble); eMMC 4.41+ reuses
  // the codes for 2013.. (same rule as the Linux mmc driver).
  s_info.mdtMonth = 0;
  s_info.mdtYear = 0;
  if (c->is_mmc) {
    uint8_t mdt = MMC_RSP_BITS(c->raw_cid, 8, 8);
    uint8_t mo = mdt >> 4;
    uint16_t yr = 1997 + (mdt & 0x0F);
    if (s_info.ext && s_info.extRev > 4 && yr < 2010) yr += 16;
    if (mo >= 1 && mo <= 12) {
      s_info.mdtMonth = mo;
      s_info.mdtYear = yr;
    }
  }
}

static void refreshSpace() {
  if (!s_mounted) {
    s_total = s_free = 0;
    return;
  }
  uint64_t t = 0, f = 0;
  if (esp_vfs_fat_info(EMMC_MOUNT_POINT, &t, &f) == ESP_OK) {
    s_total = t;
    s_free = f;
  }
}

// ---------------------------------------------------------------- operations (worker task only)
static bool doProbe(bool quiet = false) {
  if (s_mounted) {
    captureInfo(s_card);
    return true;
  }
  if (!quiet) EventLog::add(0, "eMMC: probing CLK=%d CMD=%d D0=%d @ %d kHz", s_clk, s_cmd, s_d0, s_freq);
  sdmmc_host_t host = makeHost();
  sdmmc_slot_config_t slot = makeSlot();
  esp_err_t e = sdmmc_host_init();
  if (e == ESP_OK || e == ESP_ERR_INVALID_STATE) {
    e = sdmmc_host_init_slot(host.slot, &slot);
    if (e == ESP_OK) {
      sdmmc_card_t card;
      e = sdmmc_card_init(&host, &card);
      if (e == ESP_OK) captureInfo(&card);
    }
    sdmmc_host_deinit();
  }
  if (e == ESP_OK) {
    s_probeFails = 0;
    s_lastErr[0] = 0;
    if (s_state != S_NOFS) setState(S_DETECTED);
    EventLog::add(1, "eMMC detected: %s %s, %.2f GB, eMMC %s", mfgName(s_info.mfg), s_info.name,
                  s_info.bytes / 1e9, s_info.ext ? emmcVer(s_info.extRev) : "?");
    return true;
  }
  setState(S_NONE);
  s_info.valid = false;
  setErr(e);
  if (!quiet || s_probeFails == 0) EventLog::add(quiet ? 0 : 3, "eMMC: %s", s_lastErr);
  s_probeFails++;
  return false;
}

// PC mode: initialise the chip and keep it open for raw sector access
static bool doOpenRaw() {
  if (s_rawOpen) return true;
  EventLog::add(0, "eMMC (PC mode): opening CLK=%d CMD=%d D0=%d @ %d kHz", s_clk, s_cmd, s_d0, s_freq);
  sdmmc_host_t host = makeHost();
  sdmmc_slot_config_t slot = makeSlot();
  esp_err_t e = sdmmc_host_init();
  if (e == ESP_OK || e == ESP_ERR_INVALID_STATE) {
    e = sdmmc_host_init_slot(host.slot, &slot);
    if (e == ESP_OK) e = sdmmc_card_init(&host, &s_raw);
    if (e != ESP_OK) sdmmc_host_deinit();
  }
  if (e != ESP_OK) {
    setState(S_NONE);
    s_info.valid = false;
    setErr(e);
    if (s_probeFails++ == 0) EventLog::add(3, "eMMC: %s", s_lastErr);
    return false;
  }
  if (!s_bounce) s_bounce = (uint8_t *)heap_caps_aligned_alloc(64, BOUNCE_SECT * 512, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
  captureInfo(&s_raw);
  s_probeFails = 0;
  s_lastErr[0] = 0;
  s_rawOpen = true;
  setState(S_PC);
  EventLog::add(1, "eMMC ready for the PC: %s %s, %.2f GB, %d kHz", mfgName(s_info.mfg), s_info.name,
                s_info.bytes / 1e9, s_raw.real_freq_khz);
  return true;
}

static bool doMount(bool formatIfFail) {
  if (s_mounted) return true;
  sdmmc_host_t host = makeHost();
  sdmmc_slot_config_t slot = makeSlot();
  esp_vfs_fat_sdmmc_mount_config_t mc = {};
  mc.format_if_mount_failed = formatIfFail;
  mc.max_files = 8;
  mc.allocation_unit_size = 16 * 1024;
  esp_err_t e = esp_vfs_fat_sdmmc_mount(EMMC_MOUNT_POINT, &host, &slot, &mc, &s_card);
  if (e != ESP_OK) {
    s_card = nullptr;
    if (e == ESP_FAIL) {
      setState(S_NOFS);
      strlcpy(s_lastErr, "the chip answers but has no FAT file system - format it to use it", sizeof(s_lastErr));
      EventLog::add(2, "eMMC: %s", s_lastErr);
    } else if (e == ESP_ERR_NO_MEM || e == ESP_ERR_INVALID_STATE) {
      setState(S_ERROR);
      snprintf(s_lastErr, sizeof(s_lastErr), "mount failed (%s) - FAT volume slots in use?", esp_err_to_name(e));
      EventLog::add(3, "eMMC: %s", s_lastErr);
    } else {
      setState(S_ERROR);
      setErr(e);
      EventLog::add(3, "eMMC mount failed: %s", s_lastErr);
    }
    return false;
  }
  // swap in our diskio (same driver calls + activity counting)
  BYTE pdrv = ff_diskio_get_pdrv_card(s_card);
  if (pdrv != 0xFF) {
    ff_diskio_register(pdrv, &s_dio);
    snprintf(s_drive, sizeof(s_drive), "%u:", pdrv);
  }
  s_mounted = true;
  s_lastErr[0] = 0;
  captureInfo(s_card);
  refreshSpace();
  setState(S_MOUNTED);
  StatusLed::playFx(StatusLed::Fx::CONNECT);
  EventLog::add(1, "eMMC mounted at %s: %.2f GB, %.2f GB free, %d kHz", EMMC_MOUNT_POINT, s_total / 1e9,
                s_free / 1e9, s_card->real_freq_khz);
  return true;
}

static void doUnmount(bool quiet = false) {
  if (!s_mounted) return;
  s_mounted = false;  // stop new users first
  delay(20);
  esp_vfs_fat_sdcard_unmount(EMMC_MOUNT_POINT, s_card);
  s_card = nullptr;
  s_drive[0] = 0;
  refreshSpace();
  setState(S_DETECTED);
  if (!quiet) EventLog::add(0, "eMMC unmounted");
}

static void doFormat() {
  uint32_t t0 = millis();
  EventLog::add(2, "eMMC: formatting FAT32...");
  bool ok;
  if (!s_mounted && !doMount(false)) {
    ok = doMount(true);
  } else {
    esp_err_t e = esp_vfs_fat_sdcard_format(EMMC_MOUNT_POINT, s_card);
    ok = e == ESP_OK;
    if (ok) {  // the format re-registers the IDF diskio - put ours back
      BYTE pdrv = ff_diskio_get_pdrv_card(s_card);
      if (pdrv != 0xFF) ff_diskio_register(pdrv, &s_dio);
    }
  }
  refreshSpace();
  if (ok) EventLog::add(1, "eMMC formatted in %.1f s", (millis() - t0) / 1000.0);
  else EventLog::add(3, "eMMC format failed");
}

static void savePrefs() {
  Preferences p;
  p.begin("emmc", false);
  p.putBool("en", s_en);
  p.putInt("clk", s_clk);
  p.putInt("cmd", s_cmd);
  p.putInt("d0", s_d0);
  p.putInt("freq", s_freq);
  p.end();
}

static const char *jobName(Job j) {
  switch (j) {
    case J_PROBE: return "probe";
    case J_MOUNT: return "mount";
    case J_UNMOUNT: return "unmount";
    case J_FORMAT: return "format";
    case J_FREQ: return "freq";
    case J_PINS: return "pins";
    case J_ENABLE: return "enable";
    default: return "";
  }
}

static void pcWorker() {
  doOpenRaw();
  for (;;) {
    Msg m;
    if (xQueueReceive(s_q, &m, pdMS_TO_TICKS(500)) == pdTRUE) {
      if (m.j == J_PROBE) {
        s_busy = true;
        s_jobName = "probe";
        doOpenRaw();
        s_busy = false;
        s_jobName = "";
      } else {
        EventLog::add(2, "eMMC: '%s' is not available while the chip is connected to the PC", jobName(m.j));
      }
    } else {
      static uint32_t last = 0;
      if (!s_rawOpen && millis() - last > 10000) {  // keep retrying while wires are being fixed
        last = millis();
        doOpenRaw();
      }
    }
  }
}

static void worker(void *) {
  if (s_pcMode) {
    pcWorker();
    vTaskDelete(nullptr);
  }
  if (s_en && doProbe()) doMount(false);
  uint32_t lastAuto = millis(), lastSpace = 0;
  for (;;) {
    Msg m;
    if (xQueueReceive(s_q, &m, pdMS_TO_TICKS(500)) != pdTRUE) {
      // auto re-probe every 10s while nothing answers (wires being connected)
      if (s_en && s_state == S_NONE && millis() - lastAuto > 10000) {
        lastAuto = millis();
        if (doProbe(true)) doMount(false);
      }
      if (s_mounted && s_dirty && millis() - lastSpace > 5000) {
        s_dirty = false;
        lastSpace = millis();
        refreshSpace();
      }
      continue;
    }
    s_busy = true;
    s_jobName = jobName(m.j);
    switch (m.j) {
      case J_PROBE:
        if (s_en && doProbe() && !s_mounted && s_state != S_NOFS) doMount(false);
        break;
      case J_MOUNT:
        if (s_en && (s_mounted || doProbe())) doMount(false);
        break;
      case J_UNMOUNT: doUnmount(); break;
      case J_FORMAT:
        if (s_en) doFormat();
        break;
      case J_FREQ: {
        bool was = s_mounted;
        doUnmount(true);
        s_freq = m.a;
        savePrefs();
        EventLog::add(0, "eMMC clock set to %d kHz", s_freq);
        if (s_en && doProbe() && was) doMount(false);
        break;
      }
      case J_PINS:
        doUnmount(true);
        s_clk = m.a;
        s_cmd = m.b;
        s_d0 = m.c;
        savePrefs();
        EventLog::add(0, "eMMC pins: CLK=%d CMD=%d D0=%d", s_clk, s_cmd, s_d0);
        setState(S_NONE);
        if (s_en && doProbe()) doMount(false);
        break;
      case J_ENABLE:
        s_en = m.a != 0;
        savePrefs();
        if (!s_en) {
          doUnmount(true);
          s_info.valid = false;
          setState(S_OFF);
          EventLog::add(2, "eMMC disabled (pins released)");
        } else {
          setState(S_NONE);
          EventLog::add(1, "eMMC enabled");
          if (doProbe()) doMount(false);
        }
        break;
      default: break;
    }
    s_busy = false;
    s_jobName = "";
    lastAuto = millis();
  }
}

// ---------------------------------------------------------------- public
void begin() {
  Preferences p;
  p.begin("emmc", true);
  s_en = p.getBool("en", true);
  s_clk = p.getInt("clk", EMMC_DEF_CLK);
  s_cmd = p.getInt("cmd", EMMC_DEF_CMD);
  s_d0 = p.getInt("d0", EMMC_DEF_D0);
  s_freq = p.getInt("freq", EMMC_DEF_FREQ_KHZ);
  p.end();
  if (!validPin(s_clk) || !validPin(s_cmd) || !validPin(s_d0)) {
    s_clk = EMMC_DEF_CLK;
    s_cmd = EMMC_DEF_CMD;
    s_d0 = EMMC_DEF_D0;
  }
  if (s_pcMode) s_en = true;  // exporting a disabled chip makes no sense
  s_state = s_en ? S_NONE : S_OFF;
  s_rawMtx = xSemaphoreCreateMutex();
  s_q = xQueueCreate(4, sizeof(Msg));
  xTaskCreatePinnedToCore(worker, "emmc", 8192, nullptr, 3, nullptr, 1);
}

void setPcMode(bool on) { s_pcMode = on; }
bool pcMode() { return s_pcMode; }
bool rawReady() { return s_rawOpen; }
uint32_t rawSectors() { return s_rawOpen ? s_raw.csd.capacity : 0; }

// Called from the TinyUSB task. Transfers go through a DMA bounce buffer
// (the USB buffer is not guaranteed to be DMA capable / aligned).
static bool rawXfer(bool wr, uint32_t lba, uint8_t *buf, uint32_t count) {
  if (!s_rawOpen || !s_bounce) return false;
  if (lba + count > s_raw.csd.capacity) return false;
  xSemaphoreTake(s_rawMtx, portMAX_DELAY);
  bool good = true;
  while (count && good) {
    uint32_t n = count > BOUNCE_SECT ? BOUNCE_SECT : count;
    esp_err_t e;
    if (wr) {
      memcpy(s_bounce, buf, n * 512);
      e = sdmmc_write_sectors(&s_raw, s_bounce, lba, n);
    } else {
      e = sdmmc_read_sectors(&s_raw, s_bounce, lba, n);
      if (e == ESP_OK) memcpy(buf, s_bounce, n * 512);
    }
    good = e == ESP_OK;
    if (!good) ioError(wr, lba, n, e);
    lba += n;
    buf += n * 512;
    count -= n;
    if (good) {
      if (wr) { s_wrBytes += n * 512; s_wrOps++; }
      else { s_rdBytes += n * 512; s_rdOps++; }
    }
  }
  xSemaphoreGive(s_rawMtx);
  StatusLed::driveActivity(1, wr);
  return good;
}
bool rawRead(uint32_t lba, void *buf, uint32_t count) { return rawXfer(false, lba, (uint8_t *)buf, count); }
bool rawWrite(uint32_t lba, const void *buf, uint32_t count) { return rawXfer(true, lba, (uint8_t *)buf, count); }

bool post(Job j, int a, int b, int c) {
  if (s_busy || uxQueueMessagesWaiting(s_q)) return false;
  Msg m{j, a, b, c};
  return xQueueSend(s_q, &m, 0) == pdTRUE;
}

bool busy() { return s_busy || (s_q && uxQueueMessagesWaiting(s_q)); }
State state() { return s_state; }
const char *stateName() {
  static const char *N[] = {"off", "none", "detected", "nofs", "mounted", "error", "pc"};
  return N[s_state];
}
bool enabled() { return s_en; }
bool mounted() { return s_mounted; }
fs::FS &fs() { return s_fs; }
const char *fatDrive() { return s_mounted && s_drive[0] ? s_drive : nullptr; }
void space(uint64_t &t, uint64_t &f) {
  t = s_mounted ? s_total : 0;
  f = s_mounted ? s_free : 0;
}
void markDirty() { s_dirty = true; }
uint64_t readBytes() { return s_rdBytes; }
uint64_t writeBytes() { return s_wrBytes; }
uint32_t readOps() { return s_rdOps; }
uint32_t writeOps() { return s_wrOps; }
bool healthKnown() { return s_info.valid && s_info.ext && (s_info.lifeA || s_info.lifeB || s_info.preEol); }
uint8_t lifeA() { return s_info.lifeA; }
uint8_t lifeB() { return s_info.lifeB; }
uint8_t preEol() { return s_info.preEol; }
uint64_t capacity() { return s_info.valid ? s_info.bytes : 0; }
String chipName() { return s_info.valid ? String(mfgName(s_info.mfg)) + " " + s_info.name : String(); }

void statusJson(JsonObject o) {
  o["state"] = stateName();
  o["pc"] = s_pcMode;
  o["en"] = s_en;
  o["busy"] = busy();
  o["job"] = s_jobName;
  o["mounted"] = (bool)s_mounted;
  if (s_lastErr[0]) o["err"] = s_lastErr;
  JsonObject pins = o["pins"].to<JsonObject>();
  pins["clk"] = s_clk;
  pins["cmd"] = s_cmd;
  pins["d0"] = s_d0;
  o["freq"] = s_freq;
  JsonArray fr = o["freqs"].to<JsonArray>();
  for (int f : FREQS) fr.add(f);
  o["total"] = s_mounted ? s_total : 0;
  o["free"] = s_mounted ? s_free : 0;
  o["rdTotal"] = (uint64_t)s_rdBytes;
  o["wrTotal"] = (uint64_t)s_wrBytes;
  o["rdOps"] = (uint32_t)s_rdOps;
  o["wrOps"] = (uint32_t)s_wrOps;
  o["rdErr"] = (uint32_t)s_rdErr;
  o["wrErr"] = (uint32_t)s_wrErr;
  if (s_info.valid) {
    JsonObject i = o["info"].to<JsonObject>();
    i["type"] = s_info.isMmc ? "eMMC" : "SD";
    i["name"] = s_info.name;
    i["mfg"] = s_info.mfg;
    i["mfgName"] = mfgName(s_info.mfg);
    i["oem"] = s_info.oem;
    i["rev"] = s_info.rev;
    i["serial"] = s_info.serial;
    i["bytes"] = s_info.bytes;
    i["realKhz"] = s_info.realKhz;
    if (s_info.ext) {
      i["extRev"] = s_info.extRev;
      i["ver"] = emmcVer(s_info.extRev);
      i["devType"] = s_info.devType;
      i["bootKB"] = s_info.bootKB;
      i["rpmbKB"] = s_info.rpmbKB;
      i["preEol"] = s_info.preEol;
      i["lifeA"] = s_info.lifeA;
      i["lifeB"] = s_info.lifeB;
      if (s_info.mdtMonth) {
        i["mdtM"] = s_info.mdtMonth;
        i["mdtY"] = s_info.mdtYear;
      }
      // ---- extra EXT_CSD fields (JEDEC eMMC 5.1 byte offsets), read-only ----
      const uint8_t *x = s_ext;
      auto le32 = [x](int o) { return (uint32_t)x[o] | ((uint32_t)x[o + 1] << 8) | ((uint32_t)x[o + 2] << 16) | ((uint32_t)x[o + 3] << 24); };
      auto hex = [x](int from, int n) {
        String s;
        char t[3];
        for (int k = 0; k < n; k++) {
          snprintf(t, sizeof(t), "%02X", x[from + k]);
          s += t;
        }
        return s;
      };
      JsonObject a = i["adv"].to<JsonObject>();
      a["fw"] = hex(254, 8);                 // FIRMWARE_VERSION (vendor format)
      {
        char t[9];
        int n = 0;
        bool printable = true;
        for (int k = 0; k < 8; k++) {
          uint8_t ch = x[254 + k];
          if (ch == 0) continue;
          if (ch < 0x20 || ch > 0x7E) printable = false;
          else t[n++] = (char)ch;
        }
        t[n] = 0;
        if (printable && n) a["fwTxt"] = String(t);
      }
      a["bkSup"] = x[502] & 1;               // BKOPS_SUPPORT
      a["bkEn"] = x[163] & 3;                // BKOPS_EN: bit0 manual, bit1 auto
      a["bkSt"] = x[246] & 3;                // BKOPS_STATUS: 0 none .. 3 critical
      a["cacheKB"] = le32(249) / 8;          // CACHE_SIZE is in kilobits
      a["cacheOn"] = x[33] & 1;              // CACHE_CTRL
      a["relPar"] = x[166];                  // WR_REL_PARAM
      a["relSet"] = x[167];                  // WR_REL_SET
      a["sec"] = x[231];                     // SEC_FEATURE_SUPPORT
      a["eraseKB"] = (uint32_t)x[224] * 512; // HC_ERASE_GRP_SIZE
      a["optW"] = (uint32_t)x[265] * 4;      // OPTIMAL_WRITE_SIZE (KB)
      a["optR"] = (uint32_t)x[266] * 4;      // OPTIMAL_READ_SIZE (KB)
      a["optTrim"] = x[264];                 // OPTIMAL_TRIM_UNIT_SIZE: 4KB * 2^(n-1)
      a["okSec"] = le32(242);                // CORRECTLY_PRG_SECTORS_NUM
      a["cmdq"] = x[308] & 1;                // CMDQ_SUPPORT
      a["cmdqD"] = (x[307] & 0x1F) + 1;      // CMDQ_DEPTH
      a["rst"] = x[162] & 3;                 // RST_n_FUNCTION
      a["userWp"] = x[171];                  // USER_WP
      a["bootWp"] = x[173];                  // BOOT_WP
      a["hs"] = x[185] & 0x0F;               // HS_TIMING
      a["exc"] = (uint32_t)x[54] | ((uint32_t)x[55] << 8);  // EXCEPTION_EVENTS_STATUS
      a["partSup"] = x[160];                 // PARTITIONING_SUPPORT
      a["enhAttr"] = x[156];                 // PARTITIONS_ATTRIBUTE
      bool gp = false, vh = false;
      for (int k = 143; k <= 154; k++) gp |= x[k] != 0;   // GP_SIZE_MULT
      for (int k = 270; k <= 301; k++) vh |= x[k] != 0;   // VENDOR_PROPRIETARY_HEALTH_REPORT
      a["gp"] = gp;
      if (vh) a["vendor"] = hex(270, 32);
    }
  }
}

bool extCsd(uint8_t *out) {
  if (!s_info.valid || !s_info.ext) return false;
  memcpy(out, s_ext, sizeof(s_ext));
  return true;
}

void ioErrors(uint32_t &rd, uint32_t &wr) {
  rd = s_rdErr;
  wr = s_wrErr;
}

}  // namespace Emmc
