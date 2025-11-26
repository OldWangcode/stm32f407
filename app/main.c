#include <stdbool.h>
#include <stdint.h>
#include "stm32f4xx.h"
#include "console.h"
#include "tim_delay.h"
#include "board.h"
#include "stdio.h"
#include "elog.h"



#define APP_BASE_ADDRESS 0x08010000

extern void board_lowlevel_init(void);
extern void bootloader_main(void);

int main(void)
{
//    extern void JumpApp(uint32_t base);
//    JumpApp(APP_BASE_ADDRESS);


    board_lowlevel_init();
    console_init();
    tim_delay_init();

#ifdef ELOG_OUTPUT_ENABLE
    elog_init();
    elog_set_fmt(ELOG_LVL_ASSERT, ELOG_FMT_ALL);
    elog_set_fmt(ELOG_LVL_ERROR, ELOG_FMT_LVL | ELOG_FMT_TAG | ELOG_FMT_TIME | ELOG_FMT_P_INFO);
    elog_set_fmt(ELOG_LVL_WARN, ELOG_FMT_LVL | ELOG_FMT_TAG | ELOG_FMT_TIME | ELOG_FMT_P_INFO);
    elog_set_fmt(ELOG_LVL_INFO, ELOG_FMT_LVL | ELOG_FMT_TAG | ELOG_FMT_TIME);
    elog_set_fmt(ELOG_LVL_DEBUG, ELOG_FMT_LVL | ELOG_FMT_TAG | ELOG_FMT_TIME);
    elog_set_fmt(ELOG_LVL_VERBOSE, ELOG_FMT_TAG);
    elog_start();
#endif
    
    bootloader_main();

//        if(GPIO_ReadInputDataBit(GPIOC, GPIO_Pin_4) == Bit_RESET)
//        {

//            printf("on\n");
//        }else if (GPIO_ReadInputDataBit(GPIOC, GPIO_Pin_4) == Bit_SET)
//        {
//            printf("off\n");
//        }
//    while (1)
//    {


//        uint8_t level = (GPIOC->IDR & GPIO_Pin_4) ? Bit_SET : Bit_RESET;
//        printf("level: %d\n", level);
//        tim_delay_ms(500);

//    }








}
