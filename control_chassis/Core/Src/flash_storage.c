#include "flash_storage.h"
#include "main.h"

/* F407VE: firmware occupies sectors 0..5. Each settings sector holds 8192
 * records. Erase only during startup; a sector erase stalls this single bank. */
#define SETTINGS_PAGE_BYTES (128U * 1024U)
#define SETTINGS_BASE       (FLASH_BASE + 2U * SETTINGS_PAGE_BYTES)
#define LEGACY_ADDRESS      (FLASH_BASE + 0xE0000U)

typedef struct {
    uint32_t sequence;
    uint32_t height_bits;
    uint32_t inverse_height;
    uint32_t inverse_sequence;
} HeightRecord;

static unsigned active_page;
static uintptr_t next_address[2];
static uint32_t last_sequence;
static bool initialized;

static uintptr_t PageStart(unsigned page)
{
    return SETTINGS_BASE + page * SETTINGS_PAGE_BYTES;
}

static bool ValidCheck(const HeightRecord *record)
{
    /* Each bit and its inverse occupy separate words. An interrupted erase
     * can only set bits, so it cannot turn an old record into a newer one. */
    return record->sequence != 0U &&
           record->inverse_height == ~record->height_bits &&
           record->inverse_sequence == ~record->sequence;
}

static bool EraseSpare(unsigned page)
{
    FLASH_EraseInitTypeDef erase = {0};
    uint32_t error;
    erase.TypeErase = FLASH_TYPEERASE_SECTORS;
    erase.VoltageRange = FLASH_VOLTAGE_RANGE_3;
    erase.Sector = page == 0U ? FLASH_SECTOR_6 : FLASH_SECTOR_7;
    erase.NbSectors = 1U;
    if (HAL_FLASH_Unlock() != HAL_OK) return false;
    HAL_StatusTypeDef status = HAL_FLASHEx_Erase(&erase, &error);
    HAL_FLASH_Lock();
    return status == HAL_OK;
}

bool FlashStorage_LoadSettings(AppSettings_t *settings)
{
    if (!settings) return false;
    const uint16_t capacity_kib = *(volatile const uint16_t *)FLASHSIZE_BASE;
    initialized = false;
    if (capacity_kib != 512U && capacity_kib != 1024U) return false;

    bool found = false;
    active_page = 0U;
    last_sequence = 0U;
    for (unsigned page = 0U; page < 2U; ++page) {
        next_address[page] = PageStart(page);
        const uintptr_t end = PageStart(page + 1U);
        for (uintptr_t address = PageStart(page); address < end; address += sizeof(HeightRecord)) {
            HeightRecord record;
            memcpy(&record, (const void *)(uintptr_t)address, sizeof(record));
            if (record.sequence == UINT32_MAX && record.height_bits == UINT32_MAX &&
                record.inverse_height == UINT32_MAX && record.inverse_sequence == UINT32_MAX) continue;
            /* Power loss can leave a partly programmed slot. Never reuse it. */
            next_address[page] = address + sizeof(record);
            if (ValidCheck(&record) &&
                (!found || (int32_t)(record.sequence - last_sequence) > 0)) {
                found = true;
                last_sequence = record.sequence;
                active_page = page;
                settings->magic_number = APP_SETTINGS_MAGIC_NUMBER;
                memcpy(&settings->lifter_current_height_cm, &record.height_bits, sizeof(float));
            }
        }
    }
    unsigned spare = 1U - active_page;
    if (next_address[spare] != PageStart(spare)) {
        /* The newest committed record stays in the other sector throughout. */
        next_address[spare] = EraseSpare(spare) ? PageStart(spare) : PageStart(spare + 1U);
    }
    initialized = true;
    if (found) return true;
    /* Some deployed boards may have the larger F407. Read the former sector
     * only on the physical 1 MiB part; the old format remains readable there. */
    if (capacity_kib != 1024U) return false;
    memcpy(settings, (const void *)(uintptr_t)LEGACY_ADDRESS, sizeof(*settings));
    return settings->magic_number == APP_SETTINGS_MAGIC_NUMBER ||
           settings->magic_number == APP_SETTINGS_LEGACY_MAGIC;
}

bool FlashStorage_SaveSettings(const AppSettings_t *settings)
{
    if (!initialized || !settings || settings->magic_number != APP_SETTINGS_MAGIC_NUMBER)
        return false;
    unsigned page = active_page;
    if (next_address[page] == PageStart(page + 1U)) page = 1U - page;
    if (next_address[page] == PageStart(page + 1U) || HAL_FLASH_Unlock() != HAL_OK)
        return false;

    uintptr_t address = next_address[page];
    HeightRecord record;
    record.sequence = last_sequence + 1U;
    /* Skip zero so the last word always needs programming to commit. */
    if (record.sequence == 0U) record.sequence = 1U;
    memcpy(&record.height_bits, &settings->lifter_current_height_cm, sizeof(float));
    record.inverse_height = ~record.height_bits;
    record.inverse_sequence = ~record.sequence;
    next_address[page] += sizeof(record);
    HAL_StatusTypeDef status = HAL_OK;
    for (unsigned offset = 0U; offset < sizeof(record); offset += sizeof(uint32_t)) {
        uint32_t word;
        memcpy(&word, (const uint8_t *)&record + offset, sizeof(word));
        status = HAL_FLASH_Program(FLASH_TYPEPROGRAM_WORD, address + offset, word);
        if (status != HAL_OK) break;
    }
    HAL_FLASH_Lock();
    if (status != HAL_OK || memcmp((const void *)(uintptr_t)address, &record, sizeof(record)) != 0)
        return false;
    active_page = page;
    last_sequence = record.sequence;
    return true;
}
