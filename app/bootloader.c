#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "stm32f4xx.h"
#include "bl_usart.h"
#include "ringbuffer.h"
#include "crc16.h"
#include "crc32.h"
#include "tim_delay.h"
#include "stm32_flash.h"
#include "board.h"
#include "magic_header.h"
#include "utils.h"



#define LOG_TAG     "boot"
#define LOG_LVL     ELOG_LVL_INFO
#include "elog.h"


#define BL_VERSION      "0.0.1"
#define BL_ADDRESS      0x08000000
#define BL_SIZE         (48 * 1024)
#define BOOTDELAY       3000
#define APP_VTOR_ADDR   0x08010000
#define RX_BUFFER_SIZE  (5 * 1024)
#define RX_TIMEOUT_MS   20
#define PAYLOAD_SIZE_MAX (4096 + 8) // 4096为Program最大数据长度，8为Program指令的地址(4)和长度(4)
#define PACKET_SIZE_MAX (4 + PAYLOAD_SIZE_MAX + 2) // header(1) + opcode(1) + length(2) + payload + crc16(2)

//协议常数
#define PACKET_HEADER_REQUEST 0xAA
#define PACKET_HEADER_RESPONSE 0x55

//数据包结构常数
#define PACKET_HEADER_SIZE 1
#define PACKET_OPCODE_SIZE 1
#define PACKET_LENGTH_SIZE 2
#define PACKET_CRC_SIZE 2
#define PACKET_HEADER_OFFSET 0
#define PACKET_OPCODE_OFFSET 1
#define PACKET_LENGTH_OFFSET 2
#define PACKET_PAYLOAD_OFFSET 4
#define PACKET_MIN_SIZE ( PACKET_HEADER_SIZE + PACKET_OPCODE_SIZE + PACKET_LENGTH_SIZE + PACKET_CRC_SIZE )

//参数长度常数
#define ADDR_SIZE_PARAM_LENGTH 8 //uint addr + uint size
#define ADDR_SIZE_CRC_PARAM_LENGTH 12 //uint addr + uint size + uint crc
//  数据包
typedef enum
{
    PACKET_STATE_HEADER,    // 包头
    PACKET_STATE_OPCODE,    // OPCODE
    PACKET_STATE_LENGTH,    // 长度
    PACKET_STATE_PAYLOAD,   // 数据
    PACKET_STATE_CRC16,     // CRC16

} packet_state_machine_t;

typedef enum
{
    PACKET_OPCODE_INQUERY   = 0x01,     // 查询
    PACKET_OPCODE_ERASE     = 0x81,     // 擦除
    PACKET_OPCODE_PROGRAM   = 0x82,     // 编程
    PACKET_OPCODE_VERIFY    = 0x83,     // 校验
    PACKET_OPCODE_RESET     = 0x21,     // 重启设备
    PACKET_OPCODE_BOOT      = 0x22,     // 启动应用程序

} packet_opcode_t;

typedef enum
{
    INQUERY_SUBCODE_VERSION   = 0x00,   // 版本号
    INQUERY_SUBCODE_MTU       = 0x01,   // 最大传输单元
} inquery_subcode_t;

typedef enum
{
    PACKET_ERRCODE_OK = 0,
    PACKET_ERRCODE_OPCODE,
    PACKET_ERRCODE_OVERFLOW,
    PACKET_ERRCODE_TIMEOUT,
    PACKET_ERRCODE_FORMAT,
    PACKET_ERRCODE_VERIFY,
    PACKET_ERRCODE_PARAM,
    PACKET_ERRCODE_UNKNOWN = 0xff,
} packet_errcode_t;

static uint8_t rb_buffer[RX_BUFFER_SIZE];   // 环形缓冲区
static rb_t rxrb;                           // 接收环形缓冲区句柄

static uint8_t packet_buffer[PACKET_SIZE_MAX];  // 数据包缓冲区
static uint32_t packet_index;                   // 数据包索引
static packet_state_machine_t packet_state = PACKET_STATE_HEADER; // 数据包状态机
static packet_opcode_t packet_opcode;            // 数据包操作码
static uint16_t packet_payload_length;          // 数据包负载长度

static bool application_validate(void)
{
    if(!magic_header_validate())
    {
        log_e("magic header invalid");
        return false;
    }

    uint32_t addr = magic_header_get_adderss();
    uint32_t size = magic_header_get_length();
    uint32_t crc = magic_header_get_crc32();
    uint32_t ccrc = crc32((uint8_t *)addr, size);
    if(crc != ccrc)
    {
        log_e("application crc error :expected %08X, got %08X", crc, ccrc);
        return false;

    }
    return true;

}

static void boot_application(void)
{
    if(!application_validate())
    {
        log_e("application validate failed, cannot boot");
        return;
    }

    log_w("booting application...");
    led_off(led1);
    tim_delay_ms(2);


    // TIM_DeInit(TIM3);
    // USART_DeInit(USART1);
    // USART_DeInit(USART3);
    // NVIC_DisableIRQ(TIM3_IRQn);
    // NVIC_DisableIRQ(USART1_IRQn);
    // NVIC_DisableIRQ(USART3_IRQn);
    __disable_irq(); // 关闭全局中断
    for (int i = 0; i < 8; i++)
    {
      NVIC->ICER[i] = 0xFFFFFFFF; // 禁用所有中断通道
      NVIC->ICPR[i] = 0xFFFFFFFF; // 清除所有挂起中断
    }

    SCB->VTOR = APP_VTOR_ADDR;
    extern void JumpApp(uint32_t base);
    JumpApp(APP_VTOR_ADDR);
}

/**
 * @brief 构造并发送响应包
 *
 * 组包格式:
 *   header(0x55) | opcode(1) | errcode(1) | length(2, little-endian) | payload | crc16(2, little-endian)
 *
 * @param opcode 要响应的操作码（回包中的opcode字段）
 * @param errcode 响应的错误码（packet_errcode_t）
 * @param data 指向要发送的负载数据(可为NULL)
 * @param length 负载长度（字节）
 *
 * @note 使用全局 packet_buffer 作为暂存，并通过 bl_usart_write 发送
 */
static void bl_response(packet_opcode_t opcode, packet_errcode_t errcode, const uint8_t *data, uint16_t length)
{
    uint8_t *response = packet_buffer, *prsp = response;
    put_u8_inc(&prsp, PACKET_HEADER_RESPONSE);
    put_u8_inc(&prsp, (uint8_t)opcode);
    put_u8_inc(&prsp, (uint8_t)errcode);
    put_u16_inc(&prsp, length);
    put_bytes_inc(&prsp, data, length);
    uint16_t crc = crc16(response, prsp - response);
    put_u16_inc(&prsp, crc);

    // response[0] = 0x55; // header
    // response[1] = opcode;
    // response[2] = errcode;
    // response[3] = (uint8_t)(length & 0xFF); // length low byte
    // response[4] = (uint8_t)((length >> 8) & 0xFF); // length high byte
    // if(length > 0) memcpy(&response[5], data, length);
    // uint16_t crc = crc16(response, 5 + length);
    // response[5 + length] = (uint8_t)(crc & 0xFF); // crc low byte
    // response[6 + length] = (uint8_t)((crc >> 8) & 0xFF); // crc high byte

    bl_usart_write(response, prsp - response);

}

//static inline void bl_response_ack(packet_opcode_t opcode, packet_errcode_t errcode)
//{
//    bl_response(opcode, errcode, NULL, 0);
//}


/**
 * @brief 处理 INQUERY（查询）指令
 *
 * 支持的子命令:
 *   - INQUERY_SUBCODE_VERSION (0x00): 返回 bootloader 版本字符串（不含终止符）
 *   - INQUERY_SUBCODE_MTU (0x01): 返回最大负载大小（2 字节，little-endian）
 *
 * 协议约定:
 *   payload 长度必须为 1（子命令一个字节），否则认为包格式错误并返回（当前实现不回错误包，仅打印日志）
 *
 * 使用 bl_response 发送响应。
 */
static void bl_opcode_inquery_handler(void)
{
    log_i("inquery handler");

    if(packet_payload_length != 1)
    {
        log_e("inquery packet length error");
        return;
    }

    uint8_t subcode = get_u8(packet_buffer + PACKET_PAYLOAD_OFFSET);
    switch (subcode)
    {
        case INQUERY_SUBCODE_VERSION:
        {
            bl_response(PACKET_OPCODE_INQUERY, PACKET_ERRCODE_OK, (const uint8_t *)BL_VERSION, strlen(BL_VERSION));
            break;
        }
        case INQUERY_SUBCODE_MTU:
        {
            uint8_t bmtu[2];
            put_u16(bmtu, PAYLOAD_SIZE_MAX);
            bl_response(PACKET_OPCODE_INQUERY, PACKET_ERRCODE_OK, (const uint8_t *)&bmtu, sizeof(bmtu));
            break;
        }
        default:
        {
            log_w("unknown inquery subcode: %02X", subcode);
            break;
        }
    }
}


/**
 * @brief 处理 ERASE（擦除）指令
 *
 * 协议:
 *   payload 长度应为 8:
 *     - address (4 bytes, little-endian) at payload[0..3]
 *     - size    (4 bytes, little-endian) at payload[4..7]
 *
 * 功能:
 *   校验地址范围，不允许擦除 bootloader 区域，调用 stm32_flash API 擦除，并返回结果码
 */
static void bl_opcode_erase_handler(void)
{
    log_i("erase handler");

    if(packet_payload_length != 8)
    {
        log_e("erase packet length error: %d", packet_payload_length);
        bl_response(PACKET_OPCODE_ERASE, PACKET_ERRCODE_PARAM, NULL, 0);
        return;
    }

    uint8_t *payload = packet_buffer + PACKET_PAYLOAD_OFFSET;
    uint32_t address = get_u32_inc(&payload);
    uint32_t size = get_u32_inc(&payload);

    // uint32_t address =  (packet_buffer[7] << 24) |
    //                     (packet_buffer[6] << 16) |
    //                     (packet_buffer[5] << 8) |
    //                     (packet_buffer[4]);

    // uint32_t size =     (packet_buffer[11] << 24) |
    //                     (packet_buffer[10] << 16) |
    //                     (packet_buffer[9] << 8) |
    //                     (packet_buffer[8]);



    if(address < STM32_FLASH_BASE || (address + size) > (STM32_FLASH_SIZE + STM32_FLASH_BASE))
    {
        log_e("erase address=0x%08X, size=%u out of range", address, size);
        bl_response(PACKET_OPCODE_ERASE, PACKET_ERRCODE_PARAM, NULL, 0);
        return;
    }

    if (address >= BL_ADDRESS && address < (BL_ADDRESS + BL_SIZE) )
    {
        log_e("address: 0x%08X is protected", address);
        bl_response(PACKET_OPCODE_ERASE, PACKET_ERRCODE_PARAM, NULL, 0);
    }

    log_d("erase address: 0x%08X size: %u", address, size);

    stm32_flash_unlock();
    stm32_flash_erase(address, size);
    stm32_flash_lock();

    bl_response(PACKET_OPCODE_ERASE, PACKET_ERRCODE_OK, NULL, 0);
}


/**
 * @brief 处理 PROGRAM（编程）指令
 *
 * 协议:
 *   payload 格式:
 *     - address (4 bytes)
 *     - size    (4 bytes)
 *     - data    (size bytes)
 *   因此 packet_payload_length 必须大于 8，且 size == packet_payload_length - 8
 *
 * 功能:
 *   校验地址范围和保护区，调用 stm32_flash_program 写入 flash，返回结果
 */
static void bl_opcode_program_handler(void)
{
    log_i("program handler");

    if(packet_payload_length <= ADDR_SIZE_PARAM_LENGTH)
    {
        log_e("program packet length error: %d", packet_payload_length);
        bl_response(PACKET_OPCODE_PROGRAM, PACKET_ERRCODE_PARAM, NULL, 0);
        return;
    }

    uint8_t *payload = packet_buffer + PACKET_PAYLOAD_OFFSET;
    uint32_t address = get_u32_inc(&payload);
    uint32_t size = get_u32_inc(&payload);
    uint8_t *data = payload;

    // uint32_t address =  (packet_buffer[7] << 24) |
    //                     (packet_buffer[6] << 16) |
    //                     (packet_buffer[5] << 8) |
    //                     (packet_buffer[4]);

    // uint32_t size =     (packet_buffer[11] << 24) |
    //                     (packet_buffer[10] << 16) |
    //                     (packet_buffer[9] << 8) |
    //                     (packet_buffer[8]);

    // uint8_t *data = &packet_buffer[12];

    if(address < STM32_FLASH_BASE || (address + size) > (STM32_FLASH_SIZE + STM32_FLASH_BASE))
    {
        log_e("program address: 0x%08X size: %u out of range", address, size);
        bl_response(PACKET_OPCODE_PROGRAM, PACKET_ERRCODE_PARAM, NULL, 0);
        return;
    }

    if (address >= BL_ADDRESS && address <(BL_ADDRESS + BL_SIZE) )
    {
        log_e("program address: 0x%08X is protected", address);
        bl_response(PACKET_OPCODE_PROGRAM, PACKET_ERRCODE_PARAM, NULL, 0);
        return;
    }

    if(size != packet_payload_length - ADDR_SIZE_PARAM_LENGTH)
    {
        log_e("program size %u does not match payload length %u", size, packet_payload_length - 8);
        bl_response(PACKET_OPCODE_PROGRAM, PACKET_ERRCODE_PARAM, NULL, 0);
        return;
    }

    log_i("program address: 0x%08X size: %u", address, size);

    stm32_flash_unlock();
    stm32_flash_program(address, data, size);
    stm32_flash_lock();

    bl_response(PACKET_OPCODE_PROGRAM, PACKET_ERRCODE_OK, NULL, 0);
}


/**
 * @brief 处理 VERIFY（校验）指令
 *
 * 协议:
 *   payload 长度应为 12:
 *     - address (4)
 *     - size    (4)
 *     - crc32   (4)
 *
 * 功能:
 *   读取 flash 指定区间，计算 crc32 并与传入值比较，返回校验结果
 */
static void bl_opcode_verify_handler(void)
{
    log_i("verify handler");

    if(packet_payload_length != ADDR_SIZE_CRC_PARAM_LENGTH)
    {
        log_e("verify packet length error: %d", packet_payload_length);
        bl_response(PACKET_OPCODE_VERIFY, PACKET_ERRCODE_PARAM, NULL, 0);
        return;
    }

    uint8_t *payload = packet_buffer + PACKET_PAYLOAD_OFFSET;
    uint32_t address = get_u32_inc(&payload);
    uint32_t size = get_u32_inc(&payload);
    uint32_t crc = get_u32_inc(&payload);

    // uint32_t address =  (packet_buffer[7] << 24) |
    //                     (packet_buffer[6] << 16) |
    //                     (packet_buffer[5] << 8) |
    //                     (packet_buffer[4]);

    // uint32_t size    =  (packet_buffer[11] << 24) |
    //                     (packet_buffer[10] << 16) |
    //                     (packet_buffer[9] << 8) |
    //                     (packet_buffer[8]);

    // uint32_t crc     =  (packet_buffer[15] << 24) |
    //                     (packet_buffer[14] << 16) |
    //                     (packet_buffer[13] << 8) |
    //                     (packet_buffer[12]);

    if(address < STM32_FLASH_BASE || (address + size) > (STM32_FLASH_BASE + STM32_FLASH_SIZE))
    {
        log_e("verify address: 0x%08X size: %u out of range", address, size);
        bl_response(PACKET_OPCODE_VERIFY, PACKET_ERRCODE_PARAM, NULL, 0);
        return;
    }

    log_d("verify address=0x%08X, size=%u, crc=0x%08X", address, size, crc);

    uint32_t ccrc = crc32( (uint8_t *)address, size);

    if(crc != ccrc)
    {
        log_e("verify failed: expected 0x%08X, got 0x%08X", crc, ccrc);
        bl_response(PACKET_OPCODE_VERIFY, PACKET_ERRCODE_VERIFY, NULL, 0);
        return;
    }

    bl_response(PACKET_OPCODE_VERIFY, PACKET_ERRCODE_OK, NULL, 0);
}


/**
 * @brief 处理 RESET（重启设备）指令
 *
 * 功能:
 *   发送 OK 响应后短延时，再调用 NVIC_SystemReset 触发系统复位
 */
static void bl_opcode_reset_handler(void)
{
    log_i("reset handler");
    bl_response(PACKET_OPCODE_RESET, PACKET_ERRCODE_OK, NULL, 0);
    log_w("system resetting...");
    tim_delay_ms(2);

    NVIC_SystemReset();
}


/**
 * @brief 处理 BOOT（启动应用）指令
 *
 * 功能:
 *   发送 OK 响应，关闭外设中断/外设，设置 VTOR 指向应用向量表地址，调用 JumpApp 跳转到应用
 * @note JumpApp 在其他文件中实现
 */
static void bl_opcode_boot_handler(void)
{
    log_i("boot handler");
    bl_response(PACKET_OPCODE_BOOT, PACKET_ERRCODE_OK, NULL, 0);

    boot_application();
}



/**
 * @brief 根据 packet_opcode 分发到各个操作处理函数
 *
 * 在接收到并验证完整包后调用，函数内不会再次验证包格式（假定已验证通过）
 */
static void bl_packet_handler(void)
{
    switch (packet_opcode)
    {
        case PACKET_OPCODE_INQUERY:
            // 处理查询指令
            bl_opcode_inquery_handler();
            break;
        case PACKET_OPCODE_ERASE:
            // 处理擦除指令
            bl_opcode_erase_handler();
            break;
        case PACKET_OPCODE_PROGRAM:
            // 处理编程指令
            bl_opcode_program_handler();
            break;
        case PACKET_OPCODE_VERIFY:
            // 处理校验指令
            bl_opcode_verify_handler();
            break;
        case PACKET_OPCODE_RESET:
            // 处理重启设备指令
            bl_opcode_reset_handler();
            break;
        case PACKET_OPCODE_BOOT:
            // 处理启动应用程序指令
            bl_opcode_boot_handler();
            break;
        default:
            // 未知指令
            log_w("Unknown command: %02X", packet_opcode);
            break;
    }

}

/**
 * @brief 字节接收状态机处理函数
 *
 * 每接收一个字节调用一次，根据内部状态机（header/opcode/length/payload/crc16）组装包并校验 CRC。
 * 返回值:
 *   - true: 已接收并验证完整数据包（调用者应随后调用 bl_packet_handler）
 *   - false: 包未完成或校验失败
 *
 * 该函数还实现接收超时检测（RX_TIMEOUT_MS），超时后重置状态机。
 * 全部接收数据保存在全局 packet_buffer 中，payload 从 packet_buffer[4] 开始。
 */
static bool bl_byte_handler( uint8_t byte)
{
    bool full_packet = false;
    //处理字节数据超时接收
    static uint64_t last_byte_ms;
    uint64_t now_ms = tim_get_ms();
    if(now_ms - last_byte_ms > RX_TIMEOUT_MS)
    {
        if(packet_state != PACKET_STATE_HEADER)
        {
            log_w("last packet rx timeout");
        }
        packet_index = 0;
        packet_state = PACKET_STATE_HEADER;
    }
    last_byte_ms = now_ms;

    log_v("recv: %02X", byte);

    //字节接收状态机处理
    packet_buffer[packet_index++] = byte;
    switch(packet_state)
    {
        case PACKET_STATE_HEADER:
            if(packet_buffer[PACKET_HEADER_OFFSET] == PACKET_HEADER_REQUEST)
            {
                log_d("header ok");
                packet_state = PACKET_STATE_OPCODE;
            }
            else
            {
                log_w("header error: %02X", packet_buffer[0]);
                packet_index = 0;
                packet_state = PACKET_STATE_HEADER;
            }
            break;
        case PACKET_STATE_OPCODE:
            if( packet_buffer[PACKET_OPCODE_OFFSET] == PACKET_OPCODE_INQUERY ||
                packet_buffer[PACKET_OPCODE_OFFSET] == PACKET_OPCODE_ERASE ||
                packet_buffer[PACKET_OPCODE_OFFSET] == PACKET_OPCODE_PROGRAM ||
                packet_buffer[PACKET_OPCODE_OFFSET] == PACKET_OPCODE_VERIFY ||
                packet_buffer[PACKET_OPCODE_OFFSET] == PACKET_OPCODE_RESET ||
                packet_buffer[PACKET_OPCODE_OFFSET] == PACKET_OPCODE_BOOT)
            {
                log_d("opcode ok: %02X", packet_buffer[PACKET_OPCODE_OFFSET]);
                packet_opcode = (packet_opcode_t)packet_buffer[PACKET_OPCODE_OFFSET];
                packet_state = PACKET_STATE_LENGTH;
            }
            else
            {
                log_w("opcode error: %02X", packet_buffer[PACKET_OPCODE_OFFSET]);
                // invalid opcode
                packet_index = 0;
                packet_state = PACKET_STATE_HEADER;
            }
            break;
        case PACKET_STATE_LENGTH:
            if(packet_index == PACKET_PAYLOAD_OFFSET)
            {
                uint16_t payload_length = get_u16(packet_buffer + PACKET_LENGTH_OFFSET);
                if (payload_length <= PAYLOAD_SIZE_MAX)
                {
                    log_d("length ok: %u", payload_length);
                    packet_payload_length = payload_length;
                    if (packet_payload_length > 0)
                    {
                        packet_state = PACKET_STATE_PAYLOAD;
                    }
                    else
                    {
                        packet_state = PACKET_STATE_CRC16;
                    }
                }
                else
                {
                    log_w("length error: %u", payload_length);
                    packet_index = 0;
                    packet_state = PACKET_STATE_HEADER;
                }
            }
            break;
        case PACKET_STATE_PAYLOAD:
            if(packet_index == packet_payload_length + PACKET_PAYLOAD_OFFSET)
            {
                log_d("payload receive ok");
                packet_state = PACKET_STATE_CRC16;
            }
            break;
        case PACKET_STATE_CRC16:
            if(packet_index == packet_payload_length + PACKET_MIN_SIZE)
            {

                uint16_t crc =get_u16(packet_buffer + PACKET_PAYLOAD_OFFSET + packet_payload_length);

                uint16_t ccrc = crc16( packet_buffer, PACKET_PAYLOAD_OFFSET + packet_payload_length);
                if (crc == ccrc)
                {
                    full_packet = true;
                    log_d("crc16 ok: %04X", crc);
                    log_d("packet received: opcode=%02X, length=%u", packet_opcode, packet_payload_length);
                    if(LOG_LVL >= ELOG_LVL_VERBOSE)
                    {
                        elog_hexdump("payload", 16, packet_buffer, PACKET_MIN_SIZE + packet_payload_length);
                    }
                    // printf("payload: ");
                    // for (uint32_t i = 0; i < packet_payload_length; i++)
                    // {
                    //     printf("%02X ", packet_buffer[4 + i]);
                    // }
                }
                else
                {
                    log_w("crc16 error: expected %04X, got %04X", crc, ccrc);
                }

                packet_index = 0;
                packet_state = PACKET_STATE_HEADER;
            }
            break;
        default:
            break;

    }
    return full_packet;
}


/**
 * @brief USART 接收回调（将收到的数据推入环形缓冲区）
 *
 * 此函数被 bl_usart 驱动在中断/接收完成时调用，将数据写入 rxrb，后续由主循环读取字节并处理状态机。
 *
 * @param data 指向接收数据
 * @param length 数据长度（字节）
 */
static void bl_usart_rx_handler(const uint8_t *data, uint32_t length)
{
    rb_puts(rxrb, data, length);

}

/**
 * @brief 简单按键按下检测（含去抖判断）
 *
 * 首先读取一次 key_read(key1)：如果为未按下立即返回 false。
 * 否则延时 10ms 再次读取，若仍为按下则返回 true（认为是有效按下），否则返回 false。
 *
 * @retval true  按键被稳定按下（通过 10ms 去抖检查）
 * @retval false 未按下或抖动导致判定为未按下
 *
 * 注意：该函数为非阻塞式短时检测，适合在主循环中周期性调用以判断按键事件。
 */
static bool key_trap_check(void)
{
    for(uint32_t t = 0; t < BOOTDELAY; t += 10)
    {
        tim_delay_ms(10);
        if(!key_read(key1))
        {
            return false;
        }
    }
    log_w("key pressed,trap into boot");
    return true;
}

/**
 * @brief 简单按键按下检测（含去抖判断）
 *
 * 首先读取一次 key_read(key1)：如果为未按下立即返回 false。
 * 否则延时 10ms 再次读取，若仍为按下则返回 true（认为是有效按下），否则返回 false。
 *
 * @retval true  按键被稳定按下（通过 10ms 去抖检查）
 * @retval false 未按下或抖动导致判定为未按下
 *
 * 注意：该函数为非阻塞式短时检测，适合在主循环中周期性调用以判断按键事件。
 */
static void wait_key_release(void)
{
    while(key_read(key1))
    {
        tim_delay_ms(10);
    }

}

/**
 * @brief 简单按键按下检测（防抖）
 *
 * 读取 key_read(key1) 判断按键状态：
 *  - 若首次读取为未按下，立即返回 false。
 *  - 若首次读取为按下，延时 10 ms 后再读取一次；若仍为按下则返回 true， 否则返回 false。
 *
 * @retval true  按键被稳定按下（通过 10 ms 去抖检测）
 * @retval false 未按下或抖动导致判定为未按下
 */
static bool key_press_check(void)
{
    if(!key_read(key1))
        return false;

    tim_delay_ms(10);
    if(!key_read(key1))
        return false;

    return true;
}

bool magic_header_trap_boot(void)
{
    if(!magic_header_validate())
    {
        log_w("magic header invalid, trap into boot");
        return true;
    }

    if(!application_validate())
    {
        log_w("application validate failed, trap into boot");
        return true;
    }

    return false;
}

bool rx_trap_boot(void)
{
    for(uint32_t i = 0; i < 3000; i += 10)
    {
        tim_delay_ms(10);
        if(!rb_empty(rxrb))
        {
            log_w("data received, trap into boot");
            return true;
        }
    }
    return false;
}

/**
 * @brief Bootloader 主函数逻辑（入口）
 *
 * 初始化环形缓冲区、串口并注册接收回调，进入主循环：
 *   - 从环形缓冲区逐字节取出数据，调用 bl_byte_handler 组包
 *   - 当 bl_byte_handler 返回 true（完整包）时，调用 bl_packet_handler 处理包
 *
 * @note 这是 MCU 上运行的主循环函数，应从启动代码或 main 中调用。
 */
void bootloader_main(void)
{
    log_i("Bootloader started.");

    rxrb = rb_new(rb_buffer, RX_BUFFER_SIZE);
    bl_usart_init();
    bl_usart_register_rx_callback(bl_usart_rx_handler);

    key_init(key1);

    bool trapboot = false;

    if (!trapboot)
        trapboot = magic_header_trap_boot();

    if (!trapboot)
        trapboot = key_trap_check();

    if(!trapboot)
        trapboot = rx_trap_boot();

    if (!trapboot)
        boot_application();


    led_init(led2);
    led_on(led2);

    wait_key_release();
    while(1)
    {
        if(key_press_check())
        {

            log_w("key pressed,system resetting...");
            tim_delay_ms(10);
            NVIC_SystemReset();

        }

        if(!rb_empty(rxrb))
        {
            uint8_t byte;
            rb_get(rxrb, &byte);
            if(bl_byte_handler(byte))
            {
                bl_packet_handler();
                // 处理完整数据包
            }
        }
    }
}
