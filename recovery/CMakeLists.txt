cmake_minimum_required(VERSION 3.16)

# Own partition table: identical layout to ../bridge/partitions.csv, except
# recovery_app has subtype `factory` so `idf.py flash` / `app-flash` targets
# 0x20000 automatically and cannot overwrite the bridge image in ota_0.
# NOTE: use `idf.py app-flash` (or esptool write-flash 0x20000), never
# `idf.py flash` — the on-device table must keep the `test` subtype from
# ../bridge/partitions.csv, which CONFIG_BOOTLOADER_APP_TEST needs to boot
# recovery by button.
set(PARTITION_TABLE_CUSTOM_PARTITION_TABLE "partitions_recovery.csv")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(zigbee-recovery VERSION 1.0.0)
