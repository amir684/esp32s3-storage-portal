#pragma once
#include <Arduino.h>
#include <ArduinoJson.h>

// Fast file-system operations using FatFs directly (one pass per directory)
// plus background jobs (disk analysis / recursive search) that may take a
// while on large drives and therefore must not run inside the web server task.
namespace FileOps {

bool safePath(const String &p);  // rejects "..", empty, non-absolute
String normPath(String p);       // ensures leading "/" and no trailing "/"

// List one directory of a drive (Storage::Id)
//   -> {"drv":..,"path":..,"items":[{"n":name,"d":isDir,"s":size,"t":mtime,"h":hidden}]}
bool list(uint8_t drv, const String &path, JsonDocument &doc, String &err);

// Background job (only one at a time)
enum class Job : uint8_t { NONE = 0, ANALYZE, SEARCH };
bool startAnalyze(uint8_t drv);
bool startSearch(uint8_t drv, const String &query);
void jobToJson(JsonDocument &doc);  // status + result
}  // namespace FileOps
