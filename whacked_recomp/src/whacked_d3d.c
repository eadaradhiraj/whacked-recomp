/**
 * Whacked! - XDK 4831 Direct3D8 fence/semaphore integration
 *
 * Registers the guest GPU semaphore VA (at *(device + 0x34) in XDK 4831)
 * with xboxrecomp's pushbuffer executor (RECOMP_PB_EXEC=1) so
 * BACK_END_WRITE_SEMAPHORE_RELEASE (method 0x1D70) writes progress back to
 * guest memory, unblocking D3D_BlockOnTime (0x0023F5A0).
 *
 * Addresses (Whacked!, Title ID 0x4D530027, XDK 4831):
 *   0x002529B0  D3D device pointer global
 *   dev + 0x30  pb_write_seq
 *   dev + 0x34  pb_gpu_read_ptr (points to GPU semaphore word)
 *   0x0023F4F0  KickOff(flags), ret 4
 *   0x0023F5A0  D3D_BlockOnTime(fence, flags), ret 8
 */

#define RECOMP_GENERATED_CODE
#include "gen/recomp_funcs.h"

#include <stdio.h>
#include <stdlib.h>
#include <windows.h>

#define WHACKED_D3D_DEVICE_PTR  0x002529B0u
#define WHACKED_FENCE_WAIT_MS   2000

extern void nv2a_pb_set_semaphore_target(uint32_t guest_va);

static int whacked_fence_passed(uint32_t dev, uint32_t fence)
{
    uint32_t write = MEM32(dev + 0x30);
    uint32_t sem_ptr = MEM32(dev + 0x34);
    if (!sem_ptr) return 1;
    uint32_t read = MEM32(sem_ptr);
    return (uint32_t)(write - fence) >= (uint32_t)(write - read);
}

/* D3D_BlockOnTime(DWORD fence, DWORD flags) -- ret 8 */
void sub_0023F5A0(void)
{
    static uint32_t s_semaphore_va;
    uint32_t fence = MEM32(esp + 4);
    uint32_t dev   = MEM32(WHACKED_D3D_DEVICE_PTR);

    if (!dev) {
        esp += 12;
        return;
    }

    uint32_t cur_sem = MEM32(dev + 0x34);
    if (cur_sem && cur_sem != s_semaphore_va) {
        s_semaphore_va = cur_sem;
        nv2a_pb_set_semaphore_target(s_semaphore_va);
        fprintf(stderr, "  [D3D] GPU semaphore at 0x%08X (device 0x%08X)\n",
                s_semaphore_va, dev);
        fflush(stderr);
    }

    if (!whacked_fence_passed(dev, fence)) {
        static _Thread_local int s_in_kick;
        if (!s_in_kick) {
            s_in_kick = 1;
            PUSH32(esp, 0);              /* KickOff flags */
            PUSH32(esp, 0x0023F5CFu);    /* return address */
            sub_0023F4F0();              /* ret 4 */
            s_in_kick = 0;
        }

        DWORD start = GetTickCount();
        uint32_t sp = MEM32(dev + 0x34);
        uint32_t last_read = sp ? MEM32(sp) : 0;
        while (!whacked_fence_passed(dev, fence)) {
            uint32_t cur_sp = MEM32(dev + 0x34);
            uint32_t rd = cur_sp ? MEM32(cur_sp) : 0;
            if (rd != last_read) {
                last_read = rd;
                start = GetTickCount();
            }
            if (GetTickCount() - start >= WHACKED_FENCE_WAIT_MS) {
                static int warned;
                if (warned++ < 8) {
                    fprintf(stderr, "  [D3D] fence 0x%08X not reached: GPU idle for %d ms "
                            "(write=0x%08X gpu=0x%08X)\n", fence, WHACKED_FENCE_WAIT_MS,
                            MEM32(dev + 0x30), rd);
                    fflush(stderr);
                }
                break;
            }
            Sleep(0);
        }
    }

    esp += 12; /* ret 8 */
}
