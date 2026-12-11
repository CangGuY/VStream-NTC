; ═══════════════════════════════════════════════════════════════════
;  VStream-NTC  –  x64 MASM tail-call trampolines for System32 d3d11
; ═══════════════════════════════════════════════════════════════════
;  Preserves all volatile registers (RCX, RDX, R8, R9, XMM0..3) and
;  the caller stack frame via pure indirect jump.
; ═══════════════════════════════════════════════════════════════════

EXTERN g_real_d3d11_procs:QWORD

VSTC_TRAMP MACRO name, idx
    PUBLIC name
    name PROC
        jmp qword ptr [g_real_d3d11_procs + (idx * 8)]
    name ENDP
ENDM

.code

VSTC_TRAMP VSTC_Tramp_D3D11CreateDeviceForD3D12,               0
VSTC_TRAMP VSTC_Tramp_D3DKMTCloseAdapter,                      1
VSTC_TRAMP VSTC_Tramp_D3DKMTDestroyAllocation,                 2
VSTC_TRAMP VSTC_Tramp_D3DKMTDestroyContext,                    3
VSTC_TRAMP VSTC_Tramp_D3DKMTDestroyDevice,                     4
VSTC_TRAMP VSTC_Tramp_D3DKMTDestroySynchronizationObject,      5
VSTC_TRAMP VSTC_Tramp_D3DKMTPresent,                           6
VSTC_TRAMP VSTC_Tramp_D3DKMTQueryAdapterInfo,                  7
VSTC_TRAMP VSTC_Tramp_D3DKMTSetDisplayPrivateDriverFormat,     8
VSTC_TRAMP VSTC_Tramp_D3DKMTSignalSynchronizationObject,       9
VSTC_TRAMP VSTC_Tramp_D3DKMTUnlock,                            10
VSTC_TRAMP VSTC_Tramp_D3DKMTWaitForSynchronizationObject,      11
VSTC_TRAMP VSTC_Tramp_EnableFeatureLevelUpgrade,               12
VSTC_TRAMP VSTC_Tramp_OpenAdapter10,                           13
VSTC_TRAMP VSTC_Tramp_OpenAdapter10_2,                         14
VSTC_TRAMP VSTC_Tramp_CreateDirect3D11DeviceFromDXGIDevice,    15
VSTC_TRAMP VSTC_Tramp_CreateDirect3D11SurfaceFromDXGISurface,  16
VSTC_TRAMP VSTC_Tramp_D3D11CoreCreateDevice,                   17
VSTC_TRAMP VSTC_Tramp_D3D11CoreCreateLayeredDevice,            18
VSTC_TRAMP VSTC_Tramp_D3D11CoreGetLayeredDeviceSize,           19
VSTC_TRAMP VSTC_Tramp_D3D11CoreRegisterLayers,                 20
VSTC_TRAMP VSTC_Tramp_D3D11On12CreateDevice,                   21
VSTC_TRAMP VSTC_Tramp_D3DKMTCreateAllocation,                  22
VSTC_TRAMP VSTC_Tramp_D3DKMTCreateContext,                     23
VSTC_TRAMP VSTC_Tramp_D3DKMTCreateDevice,                      24
VSTC_TRAMP VSTC_Tramp_D3DKMTCreateSynchronizationObject,       25
VSTC_TRAMP VSTC_Tramp_D3DKMTEscape,                            26
VSTC_TRAMP VSTC_Tramp_D3DKMTGetContextSchedulingPriority,      27
VSTC_TRAMP VSTC_Tramp_D3DKMTGetDeviceState,                    28
VSTC_TRAMP VSTC_Tramp_D3DKMTGetDisplayModeList,                29
VSTC_TRAMP VSTC_Tramp_D3DKMTGetMultisampleMethodList,          30
VSTC_TRAMP VSTC_Tramp_D3DKMTGetRuntimeData,                    31
VSTC_TRAMP VSTC_Tramp_D3DKMTGetSharedPrimaryHandle,            32
VSTC_TRAMP VSTC_Tramp_D3DKMTLock,                              33
VSTC_TRAMP VSTC_Tramp_D3DKMTOpenAdapterFromHdc,                34
VSTC_TRAMP VSTC_Tramp_D3DKMTOpenResource,                      35
VSTC_TRAMP VSTC_Tramp_D3DKMTQueryAllocationResidency,          36
VSTC_TRAMP VSTC_Tramp_D3DKMTQueryResourceInfo,                 37
VSTC_TRAMP VSTC_Tramp_D3DKMTRender,                            38
VSTC_TRAMP VSTC_Tramp_D3DKMTSetAllocationPriority,             39
VSTC_TRAMP VSTC_Tramp_D3DKMTSetContextSchedulingPriority,      40
VSTC_TRAMP VSTC_Tramp_D3DKMTSetDisplayMode,                    41
VSTC_TRAMP VSTC_Tramp_D3DKMTSetGammaRamp,                      42
VSTC_TRAMP VSTC_Tramp_D3DKMTSetVidPnSourceOwner,               43
VSTC_TRAMP VSTC_Tramp_D3DKMTWaitForVerticalBlankEvent,         44
VSTC_TRAMP VSTC_Tramp_D3DPerformance_BeginEvent,               45
VSTC_TRAMP VSTC_Tramp_D3DPerformance_EndEvent,                 46
VSTC_TRAMP VSTC_Tramp_D3DPerformance_GetStatus,                47
VSTC_TRAMP VSTC_Tramp_D3DPerformance_SetMarker,                48

END
