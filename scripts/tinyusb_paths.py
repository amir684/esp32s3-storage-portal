# Only for the "pcflash" env (pioarduino hybrid compile).
# The custom-compiled IDF libs keep the prebuilt libarduino_tinyusb.a, but the
# regenerated include list doesn't have its headers -> "tusb.h: No such file".
# Add them here (portable: resolves the package folder on any PC).
from os.path import join, isdir

Import("env")

libs = env.PioPlatform().get_package_dir("framework-arduinoespressif32-libs")
mcu = env.BoardConfig().get("build.mcu", "esp32s3")
base = join(libs, mcu, "include", "arduino_tinyusb")
paths = [join(base, "tinyusb", "src"), join(base, "include")]
env.Append(CPPPATH=[p for p in paths if isdir(p)])
# Link only this one prebuilt lib: copy it to its own folder, so the stock
# versions of the other (custom-compiled) libs can never be picked by mistake.
import os, shutil
src = join(libs, mcu, "lib", "libarduino_tinyusb.a")
dst_dir = join(env.subst("$BUILD_DIR"), "tinyusb_lib")
os.makedirs(dst_dir, exist_ok=True)
if os.path.isfile(src):
    shutil.copy2(src, join(dst_dir, "libarduino_tinyusb.a"))
env.Append(LIBPATH=[dst_dir])
env.Append(LIBS=["arduino_tinyusb"])
print("tinyusb_paths: added", [p for p in paths if isdir(p)])
