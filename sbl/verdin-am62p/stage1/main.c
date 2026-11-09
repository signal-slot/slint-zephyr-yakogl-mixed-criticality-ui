/* SPDX-License-Identifier: BSD-3-Clause
 *  Copyright (C) 2023-2026 Texas Instruments Incorporated
 *
 *  Redistribution and use in source and binary forms, with or without
 *  modification, are permitted provided that the following conditions
 *  are met:
 *
 *    Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 *
 *    Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the
 *    distribution.
 *
 *    Neither the name of Texas Instruments Incorporated nor the names of
 *    its contributors may be used to endorse or promote products derived
 *    from this software without specific prior written permission.
 *
 *  THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 *  "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 *  LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
 *  A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
 *  OWNER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
 *  SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
 *  LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
 *  DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
 *  THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 *  (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 *  OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

/*
 * Verdin AM62P SBL stage1, from TI's sbl_emmc_linux_stage1
 * (examples/drivers/boot/sbl_emmc_linux_multistage/sbl_emmc_linux_stage1/
 * am62px-sk/wkup-r5fss0-0_nortos/main.c, MCU+ SDK 12.01.00.28). Changes
 * (Signal Slot Inc., 2026):
 *   - the Verdin board duties (common/verdin_board.c): after Board_init()
 *     and, for the PCAL6408, after Drivers_open();
 *   - no profile print here: every line at 115200 Bd costs about 7 ms on
 *     the path to the R5F. The points go into the boot timeline record
 *     (common/yk_boot_timeline.h), which stage2 prints after it has started
 *     the MCU R5F;
 *   - YK_DDR_PROBE (board step B1): stop after DDR, board and driver init,
 *     print the TIFS version, the board report, a 2 GiB DDR test and the
 *     timeline, then wait. Nothing is loaded: the eMMC is opened (EXT_CSD
 *     read, the volatile BUS_WIDTH/HS_TIMING bytes switched, HS200 tuning)
 *     but no data block is read and nothing is written;
 *   - a failed stage2 load stops here (TI's example jumped regardless).
 */

#include <stdlib.h>
#include <string.h>
#include "ti_drivers_config.h"
#include "ti_drivers_open_close.h"
#include "ti_board_open_close.h"
#include <drivers/device_manager/sciclient.h>
#include <drivers/bootloader.h>
#include "verdin_board.h"
#include "yk_boot_timeline_api.h"
#if defined(YK_DDR_PROBE)
#include "ddr_probe.h"
#endif

/* This buffer needs to be defined for eMMC boot in case of HS device for
   image authentication
   The size of the buffer should be large enough to accomodate the appimage */
uint8_t gAppimage[0x800000] __attribute__ ((section (".bss.app"), aligned (4096)));

int32_t App_loadSelfcoreImage(Bootloader_LoadImageParams *bootLoadParams)
{
    int32_t status = SystemP_FAILURE;

    if(bootLoadParams->bootHandle != NULL)
    {
        status = Bootloader_parseMultiCoreAppImage(bootLoadParams->bootHandle, &bootLoadParams->bootImageInfo);

        if(status == SystemP_SUCCESS)
        {
            (&bootLoadParams->bootImageInfo)->cpuInfo[CSL_CORE_ID_WKUP_R5FSS0_0].clkHz = Bootloader_socCpuGetClkDefault(CSL_CORE_ID_WKUP_R5FSS0_0);
            status = Bootloader_loadSelfCpu(bootLoadParams->bootHandle, &((&bootLoadParams->bootImageInfo)->cpuInfo[CSL_CORE_ID_WKUP_R5FSS0_0]));
        }
    }

    return status;
}

void App_driversOpen()
{
    gMmcsdHandle[CONFIG_MMCSD_SBL] = MMCSD_open(CONFIG_MMCSD_SBL, &gMmcsdParams[CONFIG_MMCSD_SBL]);
    if(NULL == gMmcsdHandle[CONFIG_MMCSD_SBL])
    {
        DebugP_logError("MMCSD open failed for instance %d !!!\r\n", CONFIG_MMCSD_SBL);
    }

    gUartHandle[CONFIG_UART_SBL] = UART_open(CONFIG_UART_SBL, &gUartParams[CONFIG_UART_SBL]);
    if(NULL == gUartHandle[CONFIG_UART_SBL])
    {
        DebugP_logError("UART open failed for instance %d !!!\r\n", CONFIG_UART_SBL);
    }
}

void App_driversClose()
{
    if(gMmcsdHandle[CONFIG_MMCSD_SBL] != NULL)
    {
        MMCSD_close(gMmcsdHandle[CONFIG_MMCSD_SBL]);
        gMmcsdHandle[CONFIG_MMCSD_SBL] = NULL;
    }
    MMCSD_deinit();

    UART_close(gUartHandle[CONFIG_UART_SBL]);
    gUartHandle[CONFIG_UART_SBL] = NULL;
}

#if defined(YK_DDR_PROBE)
static void App_ddrProbe(int32_t boardStatus, int32_t i2cStatus)
{
    uint32_t errors;

    DebugP_log("\r\n[PROBE] yakogl Verdin AM62P SBL stage1, DDR probe (" __DATE__ " " __TIME__ ")\r\n");
    (void)Sciclient_getVersionCheck(1);
    DebugP_log("[PROBE] board init: %s, MOCI#: %s; eMMC %s at %u Hz input clock\r\n",
        (boardStatus == SystemP_SUCCESS) ? "ok" : "FAILED",
        (i2cStatus == SystemP_SUCCESS) ? "ok" : "FAILED",
        (gMmcsdHandle[CONFIG_MMCSD_SBL] != NULL) ? "open" : "NOT OPEN",
        (gMmcsdHandle[CONFIG_MMCSD_SBL] != NULL) ? MMCSD_getInputClk(gMmcsdHandle[CONFIG_MMCSD_SBL]) : 0u);
    verdin_board_print();
    errors = ddr_probe_run();
    yk_tl_stage1_mark("prob");
    yk_tl_stage1_handoff();
    yk_tl_print();
    DebugP_log("[PROBE] %s. Stopped here; power-cycle to boot the board as before.\r\n",
        (errors == 0u && boardStatus == SystemP_SUCCESS && i2cStatus == SystemP_SUCCESS) ? "PASS" : "FAIL");
    UART_flushTxFifo(gUartHandle[CONFIG_UART_SBL]);
    for(;;)
    {
        __asm__ volatile ("wfi");
    }
}
#endif

int main()
{
    int32_t status;
    int32_t boardStatus, i2cStatus;

    Bootloader_profileReset();
    yk_tl_stage1_start();

    Bootloader_socWaitForFWBoot();

    System_init();
    Module_clockSBLEnable();
    Module_clockSBLSetFrequency();
    yk_tl_stage1_mark("sini");

    status = Bootloader_socOpenFirewalls();
    DebugP_assertNoLog(status == SystemP_SUCCESS);

    Board_init();
    boardStatus = verdin_board_init_early();
    yk_tl_stage1_mark("bord");

    Drivers_open();
    i2cStatus = verdin_board_init_i2c();
    yk_tl_stage1_mark("drvo");

    App_driversOpen();
    yk_tl_stage1_mark("mmco");

    status = Board_driversOpen();
    DebugP_assert(status == SystemP_SUCCESS);

#if defined(YK_DDR_PROBE)
    App_ddrProbe(boardStatus, i2cStatus);
#else
    /* the board report is printed by stage2 only on a failure here */
    if((boardStatus != SystemP_SUCCESS) || (i2cStatus != SystemP_SUCCESS))
    {
        DebugP_log("[VERDIN] board init FAILED, continuing\r\n");
        verdin_board_print();
    }
#endif

    if(SystemP_SUCCESS == status)
    {
        /*
         * Wait for completion of Positive PBIST tests
         * that are started in System_init()
         */
        status = SDL_PBIST_completeAllTests();
        DebugP_assert(status == SDL_PASS);

        /* Turn On PSC devices before initializing Negative tests */
        status = SDL_PBIST_handlePSCdevices(true);
        DebugP_assert(status == SDL_PASS);

        /* Start Negative PBIST tests of all selected instances */
        status = SDL_PBIST_startAllTests(false);
        DebugP_assert(status == SDL_PASS);

        /* Wait for completion of all Negative PBIST tests */
        status = SDL_PBIST_completeAllTests();
        DebugP_assert(status == SDL_PASS);

        /* Turn Off PSC devices after completion of Negative tests */
        status = SDL_PBIST_handlePSCdevices(false);
        DebugP_assert(status == SDL_PASS);
        yk_tl_stage1_mark("pbst");

        Bootloader_openDma();

        Bootloader_LoadImageParams bootDM;

        Bootloader_Params_init(&bootDM.bootParams);

        Bootloader_BootImageInfo_init(&bootDM.bootImageInfo);

        bootDM.bootHandle = Bootloader_open(CONFIG_BOOTLOADER_EMMC_SBL, &bootDM.bootParams);

        if(bootDM.bootHandle != NULL)
        {
            ((Bootloader_Config *)bootDM.bootHandle)->scratchMemPtr = gAppimage;
            status = App_loadSelfcoreImage(&bootDM);
            yk_tl_stage1_mark("s1ld");
        }
        else
        {
            status = SystemP_FAILURE;
        }

        Bootloader_closeDma();
    }

    if(status != SystemP_SUCCESS )
    {
        DebugP_log("SBL stage 1 failed!! Stopped; power-cycle.\r\n");
        verdin_board_print();
        yk_tl_stage1_handoff();
        yk_tl_print();
        UART_flushTxFifo(gUartHandle[CONFIG_UART_SBL]);
        for(;;)
        {
            __asm__ volatile ("wfi");
        }
    }

    Board_driversClose();
    App_driversClose();
    Drivers_close();
    Board_deinit();

    /* Call DPL deinit to close the tick timer and disable interrupts before jumping to Stage2*/
    Dpl_deinit();

    Bootloader_socWriteSBLBootMagicNum();

    yk_tl_stage1_handoff();

    Bootloader_JumpSelfCpu();

    System_deinit();

    return 0;
}
