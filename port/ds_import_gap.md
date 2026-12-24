# ds.exe

image base 0x140000000, entry rva 0x3b040d0, 57 DLLs, 594 imports, **115 not implemented**

| DLL | imports | missing |
|---|---:|---:|
| bink2w64.dll (delay) | 27 | 27 |
| WINHTTP.dll | 15 | 13 |
| HID.DLL (delay) | 11 | 10 |
| libxess.dll (delay) | 6 | 6 |
| api-ms-win-crt-math-l1-1-0.dll (delay) | 43 | 6 |
| api-ms-win-crt-runtime-l1-1-0.dll (delay) | 26 | 5 |
| api-ms-win-crt-stdio-l1-1-0.dll (delay) | 23 | 5 |
| VCRUNTIME140.dll | 23 | 4 |
| api-ms-win-mm-time-l1-1-0.dll (delay) | 4 | 4 |
| api-ms-win-crt-string-l1-1-0.dll (delay) | 20 | 4 |
| api-ms-win-crt-convert-l1-1-0.dll (delay) | 8 | 4 |
| api-ms-win-crt-heap-l1-1-0.dll (delay) | 10 | 3 |
| api-ms-win-core-winrt-string-l1-1-0.dll (delay) | 5 | 3 |
| KERNEL32.dll | 170 | 2 |
| USP10.dll | 2 | 2 |
| ole32.dll (delay) | 14 | 2 |
| XINPUTUAP.dll (delay) | 2 | 2 |
| api-ms-win-core-registry-l1-1-0.dll (delay) | 2 | 2 |
| USER32.dll | 60 | 1 |
| SETUPAPI.dll | 7 | 1 |
| dxcompiler.dll (delay) | 1 | 1 |
| api-ms-win-core-processthreads-l1-1-1.dll (delay) | 1 | 1 |
| api-ms-win-security-base-l1-1-0.dll (delay) | 1 | 1 |
| api-ms-win-security-lsalookup-ansi-l2-1-0.dll (delay) | 1 | 1 |
| api-ms-win-crt-time-l1-1-0.dll (delay) | 6 | 1 |
| api-ms-win-crt-environment-l1-1-0.dll (delay) | 3 | 1 |
| api-ms-win-crt-utility-l1-1-0.dll (delay) | 4 | 1 |
| api-ms-win-core-winrt-error-l1-1-0.dll (delay) | 2 | 1 |
| api-ms-win-core-winrt-error-l1-1-1.dll (delay) | 1 | 1 |
| GDI32.dll | 10 | 0 |
| SHELL32.dll | 1 | 0 |
| OLEAUT32.dll | 5 | 0 |
| AVRT.dll | 2 | 0 |
| D3DCOMPILER_47.dll | 2 | 0 |
| WS2_32.dll | 27 | 0 |
| bcrypt.dll | 1 | 0 |
| ADVAPI32.dll (delay) | 10 | 0 |
| d3d12.dll (delay) | 3 | 0 |
| dxgi.dll (delay) | 2 | 0 |
| api-ms-win-core-heap-l1-1-0.dll (delay) | 3 | 0 |
| api-ms-win-core-localization-l1-2-0.dll (delay) | 1 | 0 |
| api-ms-win-core-processthreads-l1-1-0.dll (delay) | 1 | 0 |
| api-ms-win-core-sysinfo-l1-1-0.dll (delay) | 1 | 0 |
| api-ms-win-core-libraryloader-l1-2-0.dll (delay) | 1 | 0 |
| api-ms-win-core-heap-l2-1-0.dll (delay) | 2 | 0 |
| api-ms-win-core-string-obsolete-l1-1-0.dll (delay) | 1 | 0 |
| api-ms-win-core-console-l1-1-0.dll (delay) | 2 | 0 |
| api-ms-win-core-console-l3-2-0.dll (delay) | 1 | 0 |
| api-ms-win-core-processenvironment-l1-1-0.dll (delay) | 1 | 0 |
| api-ms-win-core-fibers-l1-1-0.dll (delay) | 2 | 0 |
| api-ms-win-core-memory-l1-1-0.dll (delay) | 1 | 0 |
| api-ms-win-core-memory-l1-1-1.dll (delay) | 2 | 0 |
| api-ms-win-core-systemtopology-l1-1-0.dll (delay) | 1 | 0 |
| steam_api64.dll (delay) | 9 | 0 |
| api-ms-win-crt-locale-l1-1-0.dll (delay) | 2 | 0 |
| api-ms-win-crt-conio-l1-1-0.dll (delay) | 1 | 0 |
| api-ms-win-core-winrt-l1-1-0.dll (delay) | 1 | 0 |

## api-ms-win-core-processthreads-l1-1-1.dll (delay)
- GetCurrentProcessorNumberEx

## api-ms-win-core-registry-l1-1-0.dll (delay)
- RegOpenKeyExW
- RegQueryValueExW

## api-ms-win-core-winrt-error-l1-1-0.dll (delay)
- SetRestrictedErrorInfo

## api-ms-win-core-winrt-error-l1-1-1.dll (delay)
- RoOriginateLanguageException

## api-ms-win-core-winrt-string-l1-1-0.dll (delay)
- WindowsDeleteStringBuffer
- WindowsPreallocateStringBuffer
- WindowsPromoteStringBuffer

## api-ms-win-crt-convert-l1-1-0.dll (delay)
- _strtod_l
- _strtoi64_l
- _strtoui64_l
- wcstombs_s

## api-ms-win-crt-environment-l1-1-0.dll (delay)
- _putenv

## api-ms-win-crt-heap-l1-1-0.dll (delay)
- _free_base
- _malloc_base
- _msize

## api-ms-win-crt-math-l1-1-0.dll (delay)
- _fdtest
- copysignf
- coshf
- exp2f
- fmax
- fmin

## api-ms-win-crt-runtime-l1-1-0.dll (delay)
- _beginthread
- _clearfp
- _controlfp
- _endthread
- _Exit

## api-ms-win-crt-stdio-l1-1-0.dll (delay)
- __stdio_common_vfprintf_s
- __stdio_common_vfwprintf_s
- __stdio_common_vsscanf
- __stdio_common_vswprintf_s
- _wfsopen

## api-ms-win-crt-string-l1-1-0.dll (delay)
- _wcsdup
- _wcsupr
- strncat_s
- wcsncat_s

## api-ms-win-crt-time-l1-1-0.dll (delay)
- clock

## api-ms-win-crt-utility-l1-1-0.dll (delay)
- abs

## api-ms-win-mm-time-l1-1-0.dll (delay)
- timeBeginPeriod
- timeEndPeriod
- timeGetDevCaps
- timeGetTime

## api-ms-win-security-base-l1-1-0.dll (delay)
- AdjustTokenPrivileges

## api-ms-win-security-lsalookup-ansi-l2-1-0.dll (delay)
- LookupPrivilegeValueA

## bink2w64.dll (delay)
- BinkClose
- BinkDoFrame
- BinkDoFrameAsyncMulti
- BinkDoFrameAsyncWait
- BinkFreeGlobals
- BinkGetFrameBuffersInfo
- BinkGetKeyFrame
- BinkGetSummary
- BinkGoto
- BinkNextFrame
- BinkOpen
- BinkOpenWaveOut
- BinkPause
- BinkRegisterFrameBuffers
- BinkRequestStopAsyncThreadsMulti
- BinkSetIOSize
- BinkSetMemory
- BinkSetOSFileCallbacks
- BinkSetSoundOnOff
- BinkSetSoundSystem
- BinkSetSoundTrack
- BinkSetSpeakerVolumes
- BinkSetWillLoop
- BinkShouldSkip
- BinkStartAsyncThread
- BinkWait
- BinkWaitStopAsyncThreadsMulti

## dxcompiler.dll (delay)
- DxcCreateInstance

## HID.DLL (delay)
- HidD_FreePreparsedData
- HidD_GetAttributes
- HidD_GetFeature
- HidD_GetManufacturerString
- HidD_GetPreparsedData
- HidD_GetProductString
- HidD_GetSerialNumberString
- HidD_SetFeature
- HidP_GetCaps
- HidP_GetValueCaps

## KERNEL32.dll
- GetComputerNameExA
- MapViewOfFileEx

## libxess.dll (delay)
- xessD3D12CreateContext
- xessD3D12Execute
- xessD3D12Init
- xessDestroyContext
- xessGetInputResolution
- xessGetProperties

## ole32.dll (delay)
- CoIncrementMTAUsage
- CoQueryProxyBlanket

## SETUPAPI.dll
- SetupDiGetDeviceInstanceIdW

## USER32.dll
- MessageBoxTimeoutA

## USP10.dll
- ScriptItemize
- ScriptShape

## VCRUNTIME140.dll
- __AdjustPointer
- __processing_throw
- __uncaught_exception
- __vcrt_InitializeCriticalSectionEx

## WINHTTP.dll
- WinHttpAddRequestHeaders
- WinHttpConnect
- WinHttpOpenRequest
- WinHttpQueryDataAvailable
- WinHttpQueryHeaders
- WinHttpReadData
- WinHttpReceiveResponse
- WinHttpSendRequest
- WinHttpSetCredentials
- WinHttpSetOption
- WinHttpSetStatusCallback
- WinHttpSetTimeouts
- WinHttpWriteData

## XINPUTUAP.dll (delay)
- XInputGetState
- XInputSetState

