/*
 * The Qubes OS Project, http://www.qubes-os.org
 *
 * Copyright (c) Invisible Things Lab
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License
 * as published by the Free Software Foundation; either version 2
 * of the License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301, USA.
 *
 */

#include "capture.h"
#include "common.h"
#include "main.h"

#include <log.h>

#pragma warning(push)
#pragma warning(disable:4200) // nonstandard extension used: zero-sized array in struct/union
#include <qubes-gui-protocol.h>
#pragma warning(pop)

#include <assert.h>
#include <cfgmgr32.h>
#include <setupapi.h>
#include <strsafe.h>

// TODO: configure timeout through registry config (milliseconds)
#define FRAME_TIMEOUT 1000

volatile LONG g_CaptureThreadEnable = 0;

static HRESULT GetFrame(IN OUT CAPTURE_CONTEXT* ctx, IN UINT timeout);
static HRESULT ReleaseFrame(IN OUT CAPTURE_CONTEXT* ctx);
static DWORD WINAPI CaptureThread(void* param);
static DWORD ShareFramebuffer(IN OUT CAPTURE_CONTEXT* ctx);

// note: win_perror* functions set last error

static IDXGIAdapter* GetAdapter(void)
{
    LogVerbose("start");
    IDXGIAdapter* ret_adapter = NULL;
    // need the ...1 interfaces for output duplication
    IDXGIFactory1* factory = NULL;
    HRESULT status = CreateDXGIFactory1(&IID_IDXGIFactory1, (void**)(&factory));
    if (FAILED(status))
    {
        win_perror2(status, "CreateDXGIFactory1");
        goto end;
    }

    IDXGIAdapter* adapter = NULL;
    UINT i = 0;
    while (IDXGIFactory1_EnumAdapters(factory, i, &adapter) != DXGI_ERROR_NOT_FOUND)
    {
        DXGI_ADAPTER_DESC desc;
        IDXGIAdapter_GetDesc(adapter, &desc);
        LogDebug("DXGI adapter %d: %s", i, desc.Description);
        // first adapter returned contains primary desktop
        if (i > 0)
            IDXGIAdapter_Release(adapter);
        else
            ret_adapter = adapter;

        i++;
    }

    IDXGIFactory1_Release(factory);
end:
    LogVerbose("end");
    return ret_adapter;
}

static ID3D11Device* GetDevice(IN IDXGIAdapter* adapter)
{
    LogVerbose("start");
    ID3D11Device* device = NULL;

    D3D_FEATURE_LEVEL supported_feature_levels[] = {
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0,
        D3D_FEATURE_LEVEL_10_1,
        D3D_FEATURE_LEVEL_10_0,
        D3D_FEATURE_LEVEL_9_1,
    };

    HRESULT status = D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, NULL,
        0, /*D3D11_CREATE_DEVICE_SINGLETHREADED | D3D11_CREATE_DEVICE_DEBUG,*/
        supported_feature_levels, ARRAYSIZE(supported_feature_levels), D3D11_SDK_VERSION,
        &device, NULL, NULL);

    if (FAILED(status))
    {
        win_perror2(status, "D3D11CreateDevice");
        return NULL;
    }

    LogVerbose("end");
    return device;
}

static IDXGIOutput1* GetOutput(IN IDXGIAdapter* adapter)
{
    LogVerbose("start");
    IDXGIOutput* output = NULL;
    UINT i = 0;

    while (IDXGIAdapter1_EnumOutputs(adapter, i, &output) != DXGI_ERROR_NOT_FOUND)
    {
        DXGI_OUTPUT_DESC desc = { 0 };

        HRESULT status = IDXGIOutput_GetDesc(output, &desc);
        if (FAILED(status))
        {
            IDXGIOutput_Release(output);
            win_perror2(status, "output->GetDesc()");
            goto fail;
        }

        LogDebug("Output %u: %s, attached to desktop: %d", i, desc.DeviceName, desc.AttachedToDesktop);

        if (desc.AttachedToDesktop)
        {
            // IDXGIOutput1 is needed for output duplication
            IDXGIOutput1* output1 = NULL;
            status = IDXGIOutput_QueryInterface(output, &IID_IDXGIOutput1, (void**)&output1);
            if (FAILED(status))
            {
                win_perror2(status, "output->QueryInterface(IDXGIOutput1)");
                IDXGIOutput_Release(output);
                goto fail;
            }

            IDXGIOutput_Release(output);
            LogVerbose("end");
            SetLastError(status);
            return output1;
        }

        IDXGIOutput_Release(output);
        i++;
    }

fail:
    LogVerbose("end");
    SetLastError((DWORD)DXGI_ERROR_NOT_FOUND);
    return NULL;
}

static IDXGIOutputDuplication* GetDuplication(IN IDXGIOutput1* output, IN ID3D11Device* device, OUT UINT* width, OUT UINT* height)
{
    LogVerbose("start");
    IDXGIOutputDuplication* duplication = NULL;
    HRESULT status = IDXGIOutput1_DuplicateOutput(output, (IUnknown*)device, &duplication);

    if (FAILED(status))
    {
        win_perror2(status, "output->DuplicateOutput()");
        goto fail;
    }

    DXGI_OUTDUPL_DESC desc;
    IDXGIOutputDuplication_GetDesc(duplication, &desc);
    LogDebug("Got output duplication. Surface dimensions = %ux%u %.2f fps, "
        L"format %d, scanline order %d, mapped in memory %d",
        desc.ModeDesc.Width, desc.ModeDesc.Height,
        (float)desc.ModeDesc.RefreshRate.Numerator / (float)desc.ModeDesc.RefreshRate.Denominator,
        desc.ModeDesc.Format, desc.ModeDesc.ScanlineOrdering,
        desc.DesktopImageInSystemMemory);

    if (!desc.DesktopImageInSystemMemory)
    {
        // this should never happen with the basic display driver
        IDXGIOutputDuplication_Release(duplication);
        LogError("TODO: desktop is not in system memory");
        SetLastError((DWORD)DXGI_ERROR_UNSUPPORTED);
        goto fail;
    }

    *width = desc.ModeDesc.Width;
    *height = desc.ModeDesc.Height;

    LogVerbose("end");
    return duplication;

fail:
    LogVerbose("end");
    return NULL;
}

static void XcLogger(IN XENCONTROL_LOG_LEVEL logLevel, IN const char* function, IN const wchar_t* format, IN va_list args)
{
    wchar_t buf[1024];

    StringCbVPrintfW(buf, sizeof(buf), format, args);
    // XC log levels are the same as ours
    _LogFormat(logLevel, /*raw=*/FALSE, function, buf);
}

// TODO: use callbacks instead of events
CAPTURE_CONTEXT* CaptureInitialize(HANDLE frame_event, HANDLE error_event)
{
    LogVerbose("start");

    CAPTURE_CONTEXT* ctx = (CAPTURE_CONTEXT*)calloc(1, sizeof(CAPTURE_CONTEXT));
    if (!ctx)
        exit(ERROR_OUTOFMEMORY);

    InitializeCriticalSection(&ctx->frame.lock);

    DWORD status = XcOpen(XcLogger, &ctx->xc);
    if (status != ERROR_SUCCESS)
    {
        win_perror2(status, "Failed to open xencontrol handle");
        goto fail;
    }

    if (!ctx->xc)
        goto fail;

    XcSetLogLevel(ctx->xc, LogGetLevel()); // XC log levels are the same as ours
    ctx->adapter = GetAdapter();
    if (!ctx->adapter)
        goto fail;

    ctx->device = GetDevice(ctx->adapter);
    if (!ctx->device)
        goto fail;

    ctx->output = GetOutput(ctx->adapter);
    if (!ctx->output)
        goto fail;

    ctx->duplication = GetDuplication(ctx->output, ctx->device, &ctx->width, &ctx->height);
    if (!ctx->duplication)
        goto fail;

    if (ShareFramebuffer(ctx) != ERROR_SUCCESS)
        goto fail;

    // get one frame to fill the framebuffer
    if (FAILED(GetFrame(ctx, 5*FRAME_TIMEOUT)))
        goto fail;

    if (FAILED(ReleaseFrame(ctx)))
        goto fail;

    ctx->frame_event = frame_event;
    ctx->ready_event = CreateEvent(NULL, FALSE, FALSE, NULL);
    ctx->error_event = error_event;

    LogVerbose("end");
    return ctx;

fail:
    CaptureTeardown(ctx);
    LogVerbose("end (%x)", GetLastError());
    return NULL;
}

// preserves last error
void CaptureTeardown(IN OUT CAPTURE_CONTEXT* ctx)
{
    LogVerbose("start");

    DWORD status = GetLastError(); // preserve
    CaptureStop(ctx);

    if (ctx->ready_event)
        CloseHandle(ctx->ready_event);

    if (ctx->xc && ctx->grant_refs)
    {
        // grants are not automatically revoked when the xeniface device handle is closed
        assert(ctx->framebuffer);
        status = XcGnttabRevokeForeignAccess(ctx->xc, ctx->framebuffer);
        if (status != ERROR_SUCCESS)
        {
            win_perror2(status, "XcGnttabRevokeForeignAccess");
        }
    }

    free(ctx->grant_refs);
    if (ctx->framebuffer)
        VirtualFree(ctx->framebuffer, 0, MEM_RELEASE);

    ReleaseFrame(ctx);
    free(ctx->move_rects);
    free(ctx->frame.changed_rects);

    DeleteCriticalSection(&ctx->frame.lock);

    if (ctx->duplication)
        IDXGIOutputDuplication_Release(ctx->duplication);

    if (ctx->output)
        IDXGIOutput1_Release(ctx->output);

    if (ctx->device)
        ID3D11Device_Release(ctx->device);

    if (ctx->adapter)
        IDXGIAdapter_Release(ctx->adapter);

    if (ctx->xc)
        XcClose(ctx->xc);

    free(ctx);
    LogVerbose("end");
    SetLastError(status);
}

HRESULT CaptureStart(IN OUT CAPTURE_CONTEXT* ctx)
{
    LogVerbose("start");
    HRESULT status = ERROR_SUCCESS;
    InterlockedExchange(&g_CaptureThreadEnable, TRUE);
    ctx->thread = CreateThread(NULL, 0, CaptureThread, ctx, 0, NULL);
    if (!ctx->thread)
    {
        InterlockedExchange(&g_CaptureThreadEnable, FALSE);
        status = win_perror("CreateThread");
    }

    LogVerbose("end");
    return status;
}

void CaptureStop(IN OUT CAPTURE_CONTEXT* ctx)
{
    LogVerbose("start");
    InterlockedExchange(&g_CaptureThreadEnable, FALSE);
    if (ctx->thread)
    {
        if (WaitForSingleObject(ctx->thread, 2 * FRAME_TIMEOUT) != WAIT_OBJECT_0)
        {
            LogWarning("capture thread timeout");
            TerminateThread(ctx->thread, 0);
        }
    }
    ctx->thread = NULL;

    LogVerbose("end");
}

static DWORD ShareFramebuffer(IN OUT CAPTURE_CONTEXT* ctx)
{
    size_t page_count = NUM_PAGES((size_t)ctx->width * ctx->height * 4);
    assert(page_count < ULONG_MAX);

    ctx->framebuffer = VirtualAlloc(NULL, page_count * PAGE_SIZE, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!ctx->framebuffer)
        return win_perror("allocating framebuffer");

    ctx->grant_refs = malloc(page_count * sizeof(ULONG));
    if (!ctx->grant_refs)
        exit(ERROR_OUTOFMEMORY);

    void* shared = NULL;
    DWORD status = XcGnttabPermitForeignAccess2(ctx->xc,
        g_GuiDomainId,
        ctx->framebuffer,
        (ULONG)page_count,
        0,
        0,
        XENIFACE_GNTTAB_READONLY,
        &shared,
        ctx->grant_refs);

    if (status != ERROR_SUCCESS)
    {
        free(ctx->grant_refs);
        ctx->grant_refs = NULL;
        return win_perror2(status, "sharing framebuffer with GUI domain");
    }

    assert(shared == ctx->framebuffer);
    return ERROR_SUCCESS;
}

// copy a rect of the mapped desktop image to the shared framebuffer
static void CopyToFramebuffer(IN OUT CAPTURE_CONTEXT* ctx, IN const RECT* rect)
{
    RECT screen = { 0, 0, (LONG)ctx->width, (LONG)ctx->height };
    RECT r;
    if (!IntersectRect(&r, rect, &screen))
        return;

    size_t row_size = (size_t)(r.right - r.left) * 4;
    for (LONG y = r.top; y < r.bottom; y++)
    {
        memcpy((BYTE*)ctx->framebuffer + ((size_t)y * ctx->width + r.left) * 4,
            ctx->frame.rect.pBits + (size_t)y * ctx->frame.rect.Pitch + (size_t)r.left * 4,
            row_size);
    }
}

static HRESULT GetFrame(IN OUT CAPTURE_CONTEXT* ctx, IN UINT timeout)
{
    LogVerbose("start");
    EnterCriticalSection(&ctx->frame.lock);
    assert(!ctx->frame.texture);

    HRESULT status = IDXGIOutputDuplication_AcquireNextFrame(ctx->duplication,
        timeout, &ctx->frame.info, &ctx->frame.texture);
    if (FAILED(status))
    {
        if (status != DXGI_ERROR_WAIT_TIMEOUT) // don't spam log with timeouts
        {
            win_perror2(status, "duplication->AcquireNextFrame()");
        }
        goto fail1;
    }

    if (ctx->frame.info.LastPresentTime.QuadPart == 0 && ctx->filled)
    {
        LogVerbose("framebuffer unchanged");
        ctx->frame.mapped = FALSE;
        goto end;
    }

    // the desktop image only matches the frame's rects while the frame is held and mapped
    status = IDXGIOutputDuplication_MapDesktopSurface(ctx->duplication, &ctx->frame.rect);
    if (FAILED(status))
    {
        win_perror2(status, "duplication->MapDesktopSurface()");
        goto fail2;
    }

    ctx->frame.mapped = TRUE;

    UINT size = ctx->frame.info.TotalMetadataBufferSize;
    UINT move_count = 0;
    UINT dirty_size = 0;
    if (size > ctx->rects_size)
    {
        DXGI_OUTDUPL_MOVE_RECT* moves = (DXGI_OUTDUPL_MOVE_RECT*)realloc(ctx->move_rects, size);
        if (moves)
            ctx->move_rects = moves;
        RECT* rects = (RECT*)realloc(ctx->frame.changed_rects, size);
        if (rects)
            ctx->frame.changed_rects = rects;
        if (!moves || !rects)
        {
            status = E_OUTOFMEMORY;
            win_perror2(status, "allocating rects buffers");
            goto fail3;
        }
        ctx->rects_size = size;
    }

    if (size > 0)
    {
        UINT move_size = 0;
        status = IDXGIOutputDuplication_GetFrameMoveRects(ctx->duplication, size, ctx->move_rects, &move_size);
        if (FAILED(status))
        {
            win_perror2(status, "GetFrameMoveRects");
            goto fail3;
        }

        // the mapped image already has the moved pixels, so a destination is just another changed area
        move_count = move_size / (UINT)sizeof(DXGI_OUTDUPL_MOVE_RECT);
        for (UINT i = 0; i < move_count; i++)
            ctx->frame.changed_rects[i] = ctx->move_rects[i].DestinationRect;

        // a move rect is bigger than a RECT, so the move destinations and the dirty rects fit in size bytes
        status = IDXGIOutputDuplication_GetFrameDirtyRects(ctx->duplication,
            size - move_count * (UINT)sizeof(RECT), ctx->frame.changed_rects + move_count, &dirty_size);
        if (FAILED(status))
        {
            win_perror2(status, "GetFrameDirtyRects");
            goto fail3;
        }
    }

    ctx->frame.changed_rects_count = move_count + dirty_size / (UINT)sizeof(RECT);

    if (!ctx->filled)
    {
        RECT screen = { 0, 0, (LONG)ctx->width, (LONG)ctx->height };
        CopyToFramebuffer(ctx, &screen);
        ctx->filled = TRUE;
    }
    else
    {
        for (UINT i = 0; i < ctx->frame.changed_rects_count; i++)
            CopyToFramebuffer(ctx, &ctx->frame.changed_rects[i]);
    }

#ifdef _DEBUG
    LogVerbose("%u move rects, %u dirty rects", move_count, ctx->frame.changed_rects_count - move_count);
    for (UINT i = 0; i < ctx->frame.changed_rects_count; i++)
        LogVerbose("DR#%u: (%d,%d) %dx%d", i, ctx->frame.changed_rects[i].left, ctx->frame.changed_rects[i].top,
            ctx->frame.changed_rects[i].right - ctx->frame.changed_rects[i].left,
            ctx->frame.changed_rects[i].bottom - ctx->frame.changed_rects[i].top);
#endif

end:
    LeaveCriticalSection(&ctx->frame.lock);
    LogVerbose("end");
    return 0;

fail3:
    ctx->frame.changed_rects_count = 0;
    IDXGIOutputDuplication_UnMapDesktopSurface(ctx->duplication);
    ctx->frame.mapped = FALSE;
fail2:
    IDXGIResource_Release(ctx->frame.texture);
    IDXGIOutputDuplication_ReleaseFrame(ctx->duplication);
fail1:
    LogVerbose("end (%x)", status);
    ctx->frame.texture = NULL;
    LeaveCriticalSection(&ctx->frame.lock);
    SetLastError(status);
    return status;
}

static HRESULT ReleaseFrame(IN OUT CAPTURE_CONTEXT* ctx)
{
    LogVerbose("start");
    EnterCriticalSection(&ctx->frame.lock);
    HRESULT status = ERROR_INVALID_PARAMETER;
    if (!ctx->frame.texture)
        goto end;

    ctx->frame.changed_rects_count = 0;

    if (ctx->frame.mapped)
    {
        status = IDXGIOutputDuplication_UnMapDesktopSurface(ctx->duplication);
        if (FAILED(status))
        {
            win_perror2(status, "duplication->UnMapDesktopSurface");
            goto end;
        }
        ctx->frame.mapped = FALSE;
    }

    status = IDXGIResource_Release(ctx->frame.texture);
    if (FAILED(status))
    {
        win_perror2(status, "frame->Release");
        goto end;
    }

    ctx->frame.texture = NULL;

    status = IDXGIOutputDuplication_ReleaseFrame(ctx->duplication);
    if (FAILED(status))
    {
        win_perror2(status, "duplication->ReleaseFrame");
        goto end;
    }

    status = ERROR_SUCCESS;
end:
    LeaveCriticalSection(&ctx->frame.lock);
    LogVerbose("end (%x)", status);
    return status;
}

static DWORD WINAPI CaptureThread(void* param)
{
    DWORD status = ERROR_SUCCESS;
    CAPTURE_CONTEXT* capture = (CAPTURE_CONTEXT*)param;
    LogDebug("starting, resolution %ux%u", capture->width, capture->height);

    while (TRUE)
    {
        LogVerbose("loop start");
        if (!InterlockedCompareExchange(&g_CaptureThreadEnable, FALSE, FALSE))
        {
            LogDebug("stopping (disabled)");
            break;
        }

        status = GetFrame(capture, FRAME_TIMEOUT);
        if (FAILED(status))
        {
            if (status == DXGI_ERROR_WAIT_TIMEOUT)
            {
                LogVerbose("frame timeout");
                continue; // no new frame available, wait for next one
            }

            LogWarning("failed to get frame");
            // this usually happens when the capture interface gets invalidated
            // (desktop change etc)
            InterlockedExchange(&g_CaptureThreadEnable, FALSE);
            // notify main loop, it'll reinitialize everything
            SetEvent(capture->error_event);
            break;
        }

        if (capture->frame.changed_rects_count == 0)
            goto end_frame; // framebuffer contents not changed

        // notify main loop that there's a new frame
        SetEvent(capture->frame_event);

        // wait until main loop processes the frame
        // XXX arbitrary timeout
        if (WaitForSingleObject(capture->ready_event, 1000) != WAIT_OBJECT_0)
        {
            LogWarning("error/timeout waiting for frame processing");
            // probably something bad happened, exit
            status = ERROR_TIMEOUT;
            ReleaseFrame(capture);
            SetEvent(capture->error_event);
            break;
        }

end_frame:
        status = ReleaseFrame(capture);
        if (FAILED(status))
        {
            LogDebug("signaling error due to failed frame release");
            SetEvent(capture->error_event);
            break;
        }
    }
    LogDebug("exiting");
    return status;
}
