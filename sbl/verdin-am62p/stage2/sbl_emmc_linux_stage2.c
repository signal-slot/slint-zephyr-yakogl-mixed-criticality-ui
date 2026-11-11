/* SPDX-License-Identifier: BSD-3-Clause
 *  Copyright (C) 2023 Texas Instruments Incorporated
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

#include <stdlib.h>
#include <string.h>
#include "ti_drivers_config.h"
#include "ti_drivers_open_close.h"
#include "ti_board_open_close.h"
#include <drivers/device_manager/sciclient.h>
#include <drivers/bootloader.h>
#include <kernel/dpl/CacheP.h>
#include "FreeRTOS.h"
#include "task.h"
#include "verdin_board.h"
#include "yk_boot_timeline.h"
#include "yk_boot_timeline_api.h"

/*
 * Verdin AM62P SBL stage2, from TI's examples/drivers/boot/common/soc/am62px/
 * sbl_emmc_linux_stage2.c (MCU+ SDK 12.01.00.28). Changes (Signal Slot Inc.,
 * 2026):
 *   - the A53 starts at the part's rate (verdin_a53_clock_hz(): 1.25 GHz, or
 *     1.0 GHz on speed grade O) instead of the SDK default 1.4 GHz;
 *   - boot timeline points (common/yk_boot_timeline.h); the timeline is
 *     printed after the MCU R5F runs and before the A53 starts (five lines;
 *     TI's profile before it only with YK_SBL_PROFILE), or not at all with
 *     YK_SBL_QUIET: the A53 waits for every line;
 *   - the eMMC reads the partition the ROM booted from (SDK patch 0001).
 */


/* This start address and length depends upon the linker memory for second stage SBL.
 *  It is necessary to change the below start address and length if in case the linker
 *  memory region for second stage SBL is changed.
 */

#define BOOTLOADER_SECOND_STAGE_RESERVED_MEMORY_START       0x9CA00000
#define BOOTLOADER_SECOND_STAGE_RESERVED_MEMORY_LENGTH      0x1D00000

/* This buffer needs to be defined for eMMC boot in case of HS device for
 *  image authentication
 *  The size of the buffer should be large enough to accomodate the appimage
 */
uint8_t gAppimage[0x1900000] __attribute__ ((section (".bss.app"), aligned (4096)));
uint32_t gImageSize = 0U;

/*  In this sample bootloader, we load appimages for RTOS/Baremetal and Linux at different offset
 *  i.e the appimage for Linux (for A53) and RTOS/Baremetal (for R5, MCU_R5) is flashed at different offset in eMMC
 *
 *  Here at one eMMC offset, there is a multi-core .appimage that holds RPRC for MCU_R5 and R5
 *  and another .appimage that holds the linux binaries(ATF, OPTEE, A53-SPL) at another offset.
 *
 *  When flashing make sure to flash images to below offset using the flash tool.
 *
 *  RTOS/Baremetal appimage (for HSM) flash at offset 0x800000 of eMMC
 *  Linux appimage (for A53) flash at offset 0xA00000 of eMMC
 */

/* call this API to stop the booting process and spin, do that you can connect
 * debugger, load symbols and then make the 'loop' variable as 0 to continue execution
 * with debugger connected.
 */
void loop_forever()
{
    volatile uint32_t loop = 1;
    while(loop)
        ;
}

void App_driversOpen()
{
    gMmcsdHandle[CONFIG_MMCSD_SBL] = NULL;

    gMmcsdHandle[CONFIG_MMCSD_SBL] = MMCSD_open(CONFIG_MMCSD_SBL, &gMmcsdParams[CONFIG_MMCSD_SBL]);
    if(NULL == gMmcsdHandle[CONFIG_MMCSD_SBL])
    {
        DebugP_logError("MMCSD open failed for instance %d !!!\r\n", CONFIG_MMCSD_SBL);
    }

    gUartHandle[CONFIG_UART_SBL] = NULL;

    gUartHandle[CONFIG_UART_SBL] = UART_open(CONFIG_UART_SBL, &gUartParams[CONFIG_UART_SBL]);
    if(NULL == gUartHandle[CONFIG_UART_SBL])
    {
        DebugP_logError("UART open failed for instance %d !!!\r\n", CONFIG_UART_SBL);
    }
}

void App_driversClose()
{
    MMCSD_close(gMmcsdHandle[CONFIG_MMCSD_SBL]);
    gMmcsdHandle[CONFIG_MMCSD_SBL] = NULL;

    UART_close(gUartHandle[CONFIG_UART_SBL]);
    gUartHandle[CONFIG_UART_SBL] = NULL;
}

#if !defined(YK_SBL_QUIET)
/* The boot timeline (common/yk_boot_timeline.h), four points a line,
 * microseconds since stage1's first instruction. The report is printed
 * between the A53's load and its start, and a line a point (yk_tl_print, with
 * TI's profile before it) held the A53 back 120 ms on the 115200 Bd console
 * (power-on boot, 2026-11-11). The last line relates the GTC to these times,
 * for the cores that stamp the GTC later (the A53 Supervisor's "[YKTL] a53"
 * lines are GTC microseconds).
 */
static void App_printTimeline(void)
{
    volatile YkBootTimeline *t = YK_TL;
    uint32_t i;

    if (yk_tl_valid() == 0)
    {
        DebugP_log("[YKTL] no timeline record at 0x%08x\r\n", YK_TL_ADDR);
        return;
    }
    for (i = 0u; (i < t->n) && (i < YK_TL_POINTS); i++)
    {
        DebugP_log("%s%c%c%c%c %u%s", ((i % 4u) == 0u) ? "[YKTL] " : " ",
            t->p[i].tag[0], t->p[i].tag[1], t->p[i].tag[2], t->p[i].tag[3], t->p[i].us,
            (((i % 4u) == 3u) || ((i + 1u) == t->n) || ((i + 1u) == YK_TL_POINTS)) ? "\r\n" : "");
    }
    {
        int32_t off = (int32_t)t->ref_us - (int32_t)(t->ref_gtc / (t->gtc_hz / 1000000u));

        DebugP_log("[YKTL] us since stage1 entry = GTC us %c %u (GTC %u Hz)\r\n",
            (off < 0) ? '-' : '+', (uint32_t)((off < 0) ? -off : off), t->gtc_hz);
    }
}
#endif

void App_printBootloaderLogs()
{
    Bootloader_profileUpdateAppimageSize(gImageSize);
    Bootloader_profileUpdateMediaAndClk(BOOTLOADER_MEDIA_EMMC, MMCSD_getInputClk(gMmcsdHandle[CONFIG_MMCSD_SBL]));

#if !defined(YK_SBL_QUIET)
    /* Use CONFIG_UART_SBL (UART0) for SBL logs */
    DebugP_uartSetDrvIndex(CONFIG_UART_SBL);

    /* Print SBL log as Linux prints log to the same UART port */
    DebugP_log("\r\n[YKSBL] Verdin AM62P SBL stage2 (" __DATE__ " " __TIME__ "), A53 at %u Hz (grade %c)\r\n",
        verdin_a53_clock_hz(), verdin_speed_grade());
#if defined(YK_SBL_PROFILE)
    /* TI's profile: sixteen lines, about 60 ms of the A53's start at 115200 Bd.
     * The timeline below has the same steps. */
    Bootloader_profilePrintProfileLog();
#endif
    App_printTimeline();
    UART_flushTxFifo(gUartHandle[CONFIG_UART_SBL]);
#endif

    /* Restore CONFIG_UART_APP (WKUP_UART) for application logs */
    DebugP_uartSetDrvIndex(CONFIG_UART_APP);

    /* Deinitialise the flash and driver peripherial used by bootloader before starting other cores,
     * so that other systems can access and reinitialise it.
     */
    App_driversClose();
}

void App_loadAndRunImages(Bootloader_LoadImageParams *bootLoadParams)
{
	int32_t status = SystemP_FAILURE;
    Bootloader_Config *bootConfig;

    if(bootLoadParams->bootHandle != NULL)
    {
        bootConfig = (Bootloader_Config *)bootLoadParams->bootHandle;
        bootConfig->coresPresentMap = 0;
        status = Bootloader_parseMultiCoreAppImage(bootLoadParams->bootHandle, &bootLoadParams->bootImageInfo);

        /* Load CPUs */
        if((status == SystemP_SUCCESS) && TRUE == Bootloader_isCorePresent(bootLoadParams->bootHandle, CSL_CORE_ID_HSM_M4FSS0_0))
        {
            (&bootLoadParams->bootImageInfo)->cpuInfo[CSL_CORE_ID_HSM_M4FSS0_0].clkHz = Bootloader_socCpuGetClkDefault(CSL_CORE_ID_HSM_M4FSS0_0);
            Bootloader_profileAddCore(CSL_CORE_ID_HSM_M4FSS0_0);
            status = Bootloader_loadCpu(bootLoadParams->bootHandle, &((&bootLoadParams->bootImageInfo)->cpuInfo[CSL_CORE_ID_HSM_M4FSS0_0]));

            if(status == SystemP_SUCCESS)
            {
                Bootloader_profileAddProfilePoint("HSM Image Load");
                gImageSize += Bootloader_getMulticoreImageSize(bootLoadParams->bootHandle);
                status += Bootloader_runCpu(bootLoadParams->bootHandle, &((&bootLoadParams->bootImageInfo)->cpuInfo[CSL_CORE_ID_HSM_M4FSS0_0]));
            }

            if(status == SystemP_FAILURE)
            {
                Bootloader_powerOffCpu(bootLoadParams->bootHandle, &((&bootLoadParams->bootImageInfo)->cpuInfo[CSL_CORE_ID_HSM_M4FSS0_0]));
            }

            Bootloader_close(bootLoadParams->bootHandle);
            return;
        }

        if((status == SystemP_SUCCESS) && Bootloader_isCorePresent(bootLoadParams->bootHandle, CSL_CORE_ID_MCU_R5FSS0_0))
        {
            if (!Bootloader_socIsMCUResetIsoEnabled())
            {
                (&bootLoadParams->bootImageInfo)->cpuInfo[CSL_CORE_ID_MCU_R5FSS0_0].clkHz = Bootloader_socCpuGetClkDefault(CSL_CORE_ID_MCU_R5FSS0_0);
                Bootloader_profileAddCore(CSL_CORE_ID_MCU_R5FSS0_0);
                status = Bootloader_loadCpu(bootLoadParams->bootHandle, &((&bootLoadParams->bootImageInfo)->cpuInfo[CSL_CORE_ID_MCU_R5FSS0_0]));

                if(status == SystemP_SUCCESS)
                {
                    Bootloader_profileAddProfilePoint("MCU R5 Image Load");
                    yk_tl_mark("mcul");
                    gImageSize += Bootloader_getMulticoreImageSize(bootLoadParams->bootHandle);
                    status += Bootloader_runCpu(bootLoadParams->bootHandle, &((&bootLoadParams->bootImageInfo)->cpuInfo[CSL_CORE_ID_MCU_R5FSS0_0]));
                    yk_tl_mark("mcur");
                }

                if(status == SystemP_FAILURE)
                {
                    Bootloader_powerOffCpu(bootLoadParams->bootHandle, &((&bootLoadParams->bootImageInfo)->cpuInfo[CSL_CORE_ID_MCU_R5FSS0_0]));
                }

                Bootloader_close(bootLoadParams->bootHandle);
            }
            return;
        }

        if((SystemP_SUCCESS == status) && (TRUE == Bootloader_isCorePresent(bootLoadParams->bootHandle, CSL_CORE_ID_A53SS0_0)))
		{
			(&bootLoadParams->bootImageInfo)->cpuInfo[CSL_CORE_ID_A53SS0_0].clkHz = verdin_a53_clock_hz();
			Bootloader_profileAddCore(CSL_CORE_ID_A53SS0_0);
            status = Bootloader_loadCpu(bootLoadParams->bootHandle, &((&bootLoadParams->bootImageInfo)->cpuInfo[CSL_CORE_ID_A53SS0_0]));

            if(status == SystemP_SUCCESS)
            {
                Bootloader_profileAddProfilePoint("A53 Image Load");
                yk_tl_mark("a53l");
                gImageSize += Bootloader_getMulticoreImageSize(bootLoadParams->bootHandle);

                App_printBootloaderLogs();
                SOC_moduleClockEnable(TISCI_DEV_MMCSD0, 0);

                /* Unlock all the control MMRs. Linux/U-boot expects all the MMRs to be unlocked */
                SOC_unlockAllMMR();

                status += Bootloader_runCpu(bootLoadParams->bootHandle, &((&bootLoadParams->bootImageInfo)->cpuInfo[CSL_CORE_ID_A53SS0_0]));
            }

            if(status == SystemP_FAILURE)
            {
                Bootloader_powerOffCpu(bootLoadParams->bootHandle, &((&bootLoadParams->bootImageInfo)->cpuInfo[CSL_CORE_ID_A53SS0_0]));
            }

            Bootloader_close(bootLoadParams->bootHandle);
            return;
        }
    }
}

/* Core boot order - First HSM, Second MCU R5 and Third A53 */
void App_bootMultipleCoreEMMC()
{
    Module_clockSBLEnable();
    Module_clockSBLSetFrequency();

    App_driversOpen();
    Bootloader_profileAddProfilePoint("SBL Drivers_open");
    yk_tl_mark("s2mm");

    Bootloader_ReservedMemInit(BOOTLOADER_SECOND_STAGE_RESERVED_MEMORY_START, \
                                BOOTLOADER_SECOND_STAGE_RESERVED_MEMORY_LENGTH);

    Bootloader_openDma();

    Bootloader_LoadImageParams bootArray[CONFIG_BOOTLOADER_NUM_INSTANCES];

    for(uint8_t inst = 0; inst < CONFIG_BOOTLOADER_NUM_INSTANCES; inst++)
    {
        Bootloader_Params_init(&bootArray[inst].bootParams);
        Bootloader_BootImageInfo_init(&bootArray[inst].bootImageInfo);
        bootArray[inst].bootHandle = Bootloader_open(inst, &bootArray[inst].bootParams);
        if(bootArray[inst].bootHandle != NULL)
        {
           ((Bootloader_Config *)bootArray[inst].bootHandle)->scratchMemPtr = gAppimage;
	    	App_loadAndRunImages(&bootArray[inst]);
        }
    }

    Bootloader_closeDma();
}

void sbl_stage2_main(void * args)
{
    int32_t status = SystemP_FAILURE;

    status = Bootloader_socIsSBLBoot();

    if(status  == SystemP_SUCCESS)
    {
        App_bootMultipleCoreEMMC();
    }

    vTaskDelete(NULL);
}
