#include "stm32_flash.h"
#include "stm32f4xx.h"
#include <string.h>
#include <stdio.h>


#define LOG_TAG     "flash"
#define LOG_LVL     ELOG_LVL_INFO
#include "elog.h"

#define FLASH_BASE_ADDRESS 0x08000000

typedef struct
{
    uint32_t sector;
    uint32_t size;

} sector_desc_t;

static const sector_desc_t sector_descs[] = {
    {FLASH_Sector_0, 16 * 1024},   // Sector 0, 16 KB
    {FLASH_Sector_1, 16 * 1024},   // Sector 1, 16 KB
    {FLASH_Sector_2, 16 * 1024},   // Sector 2, 16 KB
    {FLASH_Sector_3, 16 * 1024},   // Sector 3, 16 KB
    {FLASH_Sector_4, 64 * 1024},   // Sector 4, 64 KB
    {FLASH_Sector_5, 128 * 1024},  // Sector 5, 128 KB
    {FLASH_Sector_6, 128 * 1024},  // Sector 6, 128 KB
    {FLASH_Sector_7, 128 * 1024},  // Sector 7, 128 KB
    {FLASH_Sector_8, 128 * 1024},  // Sector 8, 128 KB
    {FLASH_Sector_9, 128 * 1024},  // Sector 9, 128 KB
    {FLASH_Sector_10, 128 * 1024},  // Sector 10, 128 KB
    {FLASH_Sector_11, 128 * 1024},  // Sector 11, 128 KB
    // Add more sectors if needed
};


// Flash operations

// Unlock the Flash for write access
void stm32_flash_unlock(void)
{
    FLASH_Unlock();
}

// Lock the Flash to prevent write access
void stm32_flash_lock(void)
{
    FLASH_Lock();
}

// Erase Flash memory from address for size bytes
void stm32_flash_erase(uint32_t address, uint32_t size)
{
    uint32_t addr = FLASH_BASE_ADDRESS;
    for(int i = 0; i < sizeof(sector_descs)/sizeof(sector_desc_t); i++)
    {
        if(addr >= address && addr < address + size)
        {
            log_i("erasing sector %u at address 0x%08lX size %lu", i, addr, sector_descs[i].size);
            FLASH_Status status = FLASH_EraseSector(sector_descs[i].sector, VoltageRange_3);
            if(status != FLASH_COMPLETE)
            {
               log_e("erase sector failed with status %d", status);
            }

        }
        addr += sector_descs[i].size;
    }
}

// Program Flash memory at address with data of size bytes
void stm32_flash_program(uint32_t address, const uint8_t *data, uint32_t size)
{
    for(uint32_t i = 0; i < size; i += 4)
    {
      if(FLASH_ProgramWord(address + i, *((uint32_t *)(data + i))) != FLASH_COMPLETE)
      {
          log_e("program word failed at address 0x%08lX", address + i);
      }
    }
}
