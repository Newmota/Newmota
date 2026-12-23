/*
  cp_main.c - Entry point of the CP image and its console input for Newmota

  Copyright (C) 2026 Christian Baars and Newmota contributors

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

/** @file cp_main.c
 * @brief Replaces cp_main.c of the SDK's application project.
 *
 * The CP image owns the console UART. It passes every received byte on to the AP image, where
 * ConsoleInput in ../platform.cpp collects them for Newmota.
 */

#include <errno.h>
#include <stddef.h>

#include <bk_private/bk_init.h>
#include <os/os.h>
// Needs os.h before it.
#include <components/shell_task.h>
#include <components/log.h>
#include <driver/mailbox_channel.h>
#include <driver/pwr_clk.h>
#include <shell_drv.h>
#include <soc/soc.h>

void rtos_set_user_app_entry(beken_thread_function_t entry);

static beken_semaphore_t console_received;

/** @brief Wakes the console task from the UART interrupt. */
static void console_indicate(void) {
    (void)rtos_set_semaphore(&console_received);
}

/** @brief Sends the received bytes inside mailbox messages; the command field holds their count. */
static void console_task(beken_thread_arg_t argument) {
    (void)argument;
    while (1) {
        mb_chnl_cmd_t message = {0};
        const size_t offset = offsetof(mb_chnl_cmd_t, param1);
        const u16 size = shell_uart.dev_drv->read(
            &shell_uart, (u8*)&message + offset, (u16)(sizeof(message) - offset));
        if (size == 0) {
            (void)rtos_get_semaphore(&console_received, BEKEN_WAIT_FOREVER);
            continue;
        }
        message.hdr.cmd = size;
        while (mb_chnl_write(MB_CHNL_AT, &message) == BK_ERR_BUSY) {
            (void)rtos_delay_milliseconds(1);
        }
    }
}

/** @brief Reads the UART in place of the SDK's shell task, which CONFIG_CLI=n leaves out. */
static void start_console(void) {
    // The first log call opens the UART without a receiver and the AP's log channel. It must come
    // before the receiver is set, and a build without SDK log lines may make none.
    (void)shell_log_raw_data(NULL, 0);
    // The SDK's AT server, the owner of this mailbox channel, is in neither image.
    if (rtos_init_semaphore(&console_received, 1) != kNoErr ||
        mb_chnl_open(MB_CHNL_AT, NULL) != BK_OK ||
        rtos_create_thread(NULL, CONFIG_LOG_TASK_PRIO, "console", console_task, 1024, NULL) !=
            kNoErr) {
        BK_LOG_RAW("CP: console input failed\r\n");
        return;
    }
    (void)shell_uart.dev_drv->io_ctrl(
        &shell_uart, SHELL_IO_CTRL_SET_RX_ISR, (void*)console_indicate);
}

/**
 * @brief Powers PSRAM up before the AP starts and checks that it holds data.
 *
 * The AP's first PSRAM request counts as granted even if the CP does not answer or reports a
 * failure, so PSRAM has to work before the AP starts. The AP's permanent block in ../entry.cpp
 * keeps it powered. The test uses the first bytes of PSRAM_MEM_SLAB_USER in ram_regions.csv,
 * which holds no data. Only a failure is printed.
 */
static void start_psram(void) {
    const bk_err_t status =
        bk_pm_module_vote_psram_ctrl(PM_POWER_PSRAM_MODULE_NAME_APP, PM_POWER_MODULE_STATE_ON);
    volatile uint32_t* const memory = (volatile uint32_t*)SOC_PSRAM_DATA_BASE;
    memory[0] = 0x12345678U;
    memory[1] = 0xEDCBA987U;
    const uint32_t first = memory[0];
    const uint32_t second = memory[1];
    if (status != BK_OK || first != 0x12345678U || second != 0xEDCBA987U) {
        BK_LOG_RAW(
            "CP: PSRAM failed (%d, %08x %08x)\r\n", (int)status, (unsigned)first, (unsigned)second);
    }
}

/** @brief Starts the AP image; bk_init() calls this once the CP's services are up. */
static void start_application(beken_thread_arg_t argument) {
    (void)argument;
    start_psram();
    bk_pm_module_vote_boot_cp1_ctrl(PM_BOOT_CP1_MODULE_NAME_APP, PM_POWER_MODULE_STATE_ON);
}

// The SDK's use of sscanf() links newlib's stdio, which refers to these. Nothing calls them.
int _close(int file) {
    (void)file;
    errno = ENOSYS;
    return -1;
}

int _lseek(int file, int offset, int whence) {
    (void)file;
    (void)offset;
    (void)whence;
    errno = ENOSYS;
    return -1;
}

int _read(int file, char* buffer, int length) {
    (void)file;
    (void)buffer;
    (void)length;
    errno = ENOSYS;
    return -1;
}

int _write(int file, const char* buffer, int length) {
    (void)file;
    (void)buffer;
    (void)length;
    errno = ENOSYS;
    return -1;
}

int main(void) {
    rtos_set_user_app_entry(start_application);
    bk_init();
    start_console();
    return 0;
}
