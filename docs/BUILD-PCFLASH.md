# בנייה מיוחדת: `esp32s3-usb-portal-pcflash`

## למה צריך בנייה מיוחדת

ב-`platformio.ini` יש שתי סביבות. שתיהן משתמשות באותו קוד, וההבדל ביניהן הוא המתג `FLASH_PC_DRIVE`.

| | `esp32s3-usb-portal` (רגילה) | `esp32s3-usb-portal-pcflash` (מיוחדת) |
|---|---|---|
| ספריות ESP-IDF | מוכנות מראש | מקומפלות מהמקור |
| זמן בנייה | כדקה | כ-10 דקות בפעם הראשונה, ואחר כך 1–3 דקות |
| הפלאש הפנימי | LittleFS | FAT |
| מצב "חבר למחשב" | כונן אחד (eMMC) | שני כוננים (eMMC + פלאש פנימי) |
| גישה לפלאש מהמחשב | WebDAV בלבד | WebDAV + כונן USB |

כדי לייצא את הפלאש למחשב צריך שני שינויים בהגדרות ESP-IDF:
- `FATFS_VOLUME_COUNT=4`: בספריות המוכנות יש רק 2 כונני FAT, וה-USB וה-eMMC כבר תופסים אותם.
- `WL_SECTOR_SIZE=512`: כך Windows קורא את אותם סקטורים ישירות.

את השינויים האלה אי אפשר להחיל על הספריות המוכנות. לכן PlatformIO בונה בבנייה הזו את ESP-IDF מהמקור (`custom_sdkconfig`).

## איך לבנות בלי לבזבז זמן

1. **להשתמש ב-pio הנכון.** מטרמינל צריך להריץ:
   `~/.platformio/penv/Scripts/pio run -e esp32s3-usb-portal-pcflash`
   ה-`pio` שמופיע ב-PATH של bash הוא גרסה ישנה (6.1.18), והוא נכשל עם `CMAKE_C_COMPILER not set`.
   אפשר גם לבנות מכפתורי PlatformIO ב-VS Code: בוחרים את ה-env בשורת המצב ולוחצים Build.

2. **לא לבנות פעמיים במקביל.**
   - כל שמירה של `platformio.ini` מפעילה בנייה אוטומטית של תוסף PlatformIO ב-VS Code.
   - אם מתחילים בנייה נוספת לפני שהיא מסתיימת, שתיהן מתנגשות ונכשלות בשגיאות מוזרות, כמו `target-__idf_.dummy`, WinError 3/145 או `component_requires.temp.cmake`.
   - לכן מחכים שהבנייה האוטומטית תסתיים, או משתמשים רק בה.

3. **לא לשנות את `custom_sdkconfig` בלי צורך.**
   - כל שינוי בו, אפילו בסדר השורות, מקמפל מחדש את כל ESP-IDF, כ-10 דקות.
   - שינויים ב-`src/`, ב-`web/` או ב-`build_flags` נבנים מהר.

4. **לא לעבור בין הסביבות סתם.**
   - הספריות המקומפלות נשמרות בחבילה משותפת: `~/.platformio/packages/framework-arduinoespressif32-libs`.
   - בנייה של הסביבה הרגילה, או של פרויקט אחר עם אותה פלטפורמה, מחזירה את החבילה למקור.
   - אחרי זה הבנייה המיוחדת הבאה שוב לוקחת כ-10 דקות.
   - **מומלץ לבחור סביבה אחת ולעבוד רק איתה.**
   - **`default_envs` חייב להיות ה-env שעובדים איתו.** כרגע מוגדר `esp32s3-usb-portal-pcflash`.
     הבנייה האוטומטית של VS Code בונה את ה-env שמוגדר כברירת מחדל. אם ברירת המחדל היא הרגילה, כל שמירה של `platformio.ini` מחזירה את הספריות למקור, ו-pcflash יתקמפל שוב מאפס. זה בדיוק מה שקרה לנו.

5. **תיקיית הבנייה חייבת להיות מחוץ ל-OneDrive ובנתיב קצר.** בקובץ מוגדר `build_dir = C:/pio/s3usb`, ולא כדאי לשנות את זה.
   - ESP-IDF יוצר נתיבים עמוקים, ונתיב הפרויקט ב-OneDrive עובר את מגבלת 260 התווים של Windows.
   - בנוסף, OneDrive נועל קבצים בזמן הבנייה.

6. **במחשב חדש:**
   - הבנייה הראשונה מורידה ESP-IDF וכלים, ויכולה לקחת 15–30 דקות. זה תקין.
   - אם היא נכשלת עם `ModuleNotFoundError: SCons...`, פשוט מריצים שוב.

## באגים שכבר תוקנו (לא לחפש שוב)

| שגיאה | הסיבה | התיקון (כבר ב-`platformio.ini`) |
|---|---|---|
| `https_server.crt.S not found` | רכיב הענן esp_insights | `custom_component_remove` לרכיבי הענן |
| `'struct FATFS' has no member named 'ssize'` | ספריות SD/SD_MMC בודקות מאקרו ישן. אי אפשר להוציא אותן מהבנייה: pioarduino מתעלם מ-selective compilation | `-D_MAX_SS=512` |
| `'USBMSC' does not name a type` | הבנייה מוחקת את הגדרות `CONFIG_TINYUSB_*` מ-sdkconfig.h, אבל הספרייה המוכנה נשארת | כל ערכי `CONFIG_TINYUSB_*` המקוריים ב-`build_flags` |
| `tusb.h: No such file or directory` | אחרי איפוס הספריות, רשימת ה-include שנוצרת מחדש לא כוללת את TinyUSB | `scripts/tinyusb_paths.py` (extra_scripts של pcflash) |
| PSRAM לא עובד | הבסיס של הבנייה הוא Quad PSRAM | הגדרות OPI מפורשות ב-`custom_sdkconfig` |

## מעבר בין הבניות על הלוח

- **מרגילה למיוחדת:**
  - בהפעלה הראשונה הקבצים ב-LittleFS מועתקים ל-PSRAM, הפלאש מפורמט ל-FAT, והקבצים חוזרים אליו.
  - אם הקבצים גדולים מדי בשביל PSRAM, הפלאש נשאר LittleFS, ושום דבר לא נמחק.
- **ממיוחדת לרגילה:**
  - הבנייה הרגילה לא מוחקת פלאש שיש בו FAT. במקום זה היא מציגה שגיאה: "flash holds FAT from the pcflash build".
  - כדי לחזור לרגילה, קודם מעתיקים את הקבצים מהפלאש, דרך הפורטל או מהמחשב.
  - אחר כך מוחקים את המחיצה: `pio run -e esp32s3-usb-portal -t erase` ואז upload. **זה מוחק גם את ההגדרות (NVS).**

## העלאה ל-ESP

- **OTA דרך הפורטל:** מערכת ← עדכון קושחה. הקובץ:
  `C:\pio\s3usb\esp32s3-usb-portal-pcflash\firmware.bin` (בבנייה הרגילה: `...\esp32s3-usb-portal\firmware.bin`).
- **דרך COM:** `~/.platformio/penv/Scripts/pio run -e esp32s3-usb-portal-pcflash -t upload`.
- טבלת המחיצות זהה בשתי הבניות, ולכן OTA עובד בשתיהן.

## גיבוי

התיקיות `managed_components` ו-`.dummy` בתיקיית הפרויקט נוצרות אוטומטית בבנייה המיוחדת. גודלן כ-300MB, ואין צורך לגבות אותן. כמו `.pio`, הן נוצרות מחדש בבנייה הבאה.
