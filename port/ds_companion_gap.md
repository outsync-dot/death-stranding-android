# oo2core_7_win64.dll

image base 0x180000000, entry rva 0xc029c, 1 DLLs, 66 imports, **0 not implemented**

| DLL | imports | missing |
|---|---:|---:|
| KERNEL32.dll | 66 | 0 |

# bink2w64.dll

image base 0x180000000, entry rva 0x37f58, 4 DLLs, 108 imports, **8 not implemented**

| DLL | imports | missing |
|---|---:|---:|
| WINMM.dll | 12 | 8 |
| USER32.dll | 8 | 0 |
| KERNEL32.dll | 86 | 0 |
| ole32.dll | 2 | 0 |

## WINMM.dll
- waveOutClose
- waveOutPause
- waveOutPrepareHeader
- waveOutReset
- waveOutRestart
- waveOutSetVolume
- waveOutUnprepareHeader
- waveOutWrite

# dxcompiler.dll

image base 0x180000000, entry rva 0xd40974, 16 DLLs, 311 imports, **22 not implemented**

| DLL | imports | missing |
|---|---:|---:|
| api-ms-win-crt-math-l1-1-0.dll | 50 | 7 |
| OLEAUT32.dll | 10 | 4 |
| api-ms-win-crt-runtime-l1-1-0.dll | 21 | 4 |
| MSVCP140.dll | 73 | 2 |
| KERNEL32.dll | 78 | 1 |
| VCRUNTIME140.dll | 18 | 1 |
| api-ms-win-crt-string-l1-1-0.dll | 21 | 1 |
| api-ms-win-crt-stdio-l1-1-0.dll | 16 | 1 |
| api-ms-win-crt-convert-l1-1-0.dll | 7 | 1 |
| ole32.dll | 3 | 0 |
| ADVAPI32.dll | 3 | 0 |
| VCRUNTIME140_1.dll | 1 | 0 |
| api-ms-win-crt-heap-l1-1-0.dll | 4 | 0 |
| api-ms-win-crt-utility-l1-1-0.dll | 2 | 0 |
| api-ms-win-crt-environment-l1-1-0.dll | 1 | 0 |
| api-ms-win-crt-time-l1-1-0.dll | 3 | 0 |

## api-ms-win-crt-convert-l1-1-0.dll
- mbsrtowcs

## api-ms-win-crt-math-l1-1-0.dll
- cosh
- coshf
- exp2f
- nearbyint
- nearbyintf
- sinh
- tanh

## api-ms-win-crt-runtime-l1-1-0.dll
- _execute_onexit_table
- _seh_filter_dll
- fegetround
- fesetround

## api-ms-win-crt-stdio-l1-1-0.dll
- _wsopen_dispatch

## api-ms-win-crt-string-l1-1-0.dll
- wcscmp

## KERNEL32.dll
- CompareStringOrdinal

## MSVCP140.dll
- ?_Winerror_map@std@@YAHH@Z
- ?id@?$codecvt@_WDU_Mbstatet@@@std@@2V0locale@2@A

## OLEAUT32.dll
- #10
- #149
- #150
- #313

## VCRUNTIME140.dll
- __std_type_info_destroy_list

# dxil.dll

image base 0x180000000, entry rva 0x10b280, 3 DLLs, 89 imports, **0 not implemented**

| DLL | imports | missing |
|---|---:|---:|
| KERNEL32.dll | 85 | 0 |
| ADVAPI32.dll | 3 | 0 |
| ole32.dll | 1 | 0 |

# d3dcompiler_47.dll

image base 0x180000000, entry rva 0x266d60, 8 DLLs, 211 imports, **99 not implemented**

| DLL | imports | missing |
|---|---:|---:|
| api-ms-win-crt-private-l1-1-0.dll | 109 | 98 |
| KERNEL32.dll | 75 | 1 |
| api-ms-win-crt-string-l1-1-0.dll | 6 | 0 |
| api-ms-win-crt-math-l1-1-0.dll | 3 | 0 |
| api-ms-win-crt-runtime-l1-1-0.dll | 4 | 0 |
| ADVAPI32.dll | 12 | 0 |
| api-ms-win-crt-time-l1-1-0.dll | 1 | 0 |
| RPCRT4.dll | 1 | 0 |

## api-ms-win-crt-private-l1-1-0.dll
- __unDName
- _o___std_type_info_destroy_list
- _o___stdio_common_vsnprintf_s
- _o___stdio_common_vsnwprintf_s
- _o___stdio_common_vsprintf
- _o___stdio_common_vsprintf_s
- _o___stdio_common_vsscanf
- _o___stdio_common_vswprintf
- _o___stdio_common_vswprintf_s
- _o__atoi64
- _o__callnewh
- _o__cexit
- _o__chsize_s
- _o__close
- _o__configure_narrow_argv
- _o__crt_atexit
- _o__errno
- _o__execute_onexit_table
- _o__filelengthi64
- _o__fpclass
- _o__get_osfhandle
- _o__initialize_narrow_environment
- _o__initialize_onexit_table
- _o__invalid_parameter_noinfo
- _o__lseeki64
- _o__mbscmp
- _o__mbstrlen
- _o__memicmp
- _o__open_osfhandle
- _o__purecall
- _o__read
- _o__register_onexit_function
- _o__seh_filter_dll
- _o__strdup
- _o__stricmp
- _o__strnicmp
- _o__strtoui64
- _o__wcsdup
- _o__wcsicmp
- _o__wcsnicmp
- _o__wfsopen
- _o__wfullpath
- _o__wgetenv
- _o__wmakepath_s
- _o__write
- _o__wsopen_s
- _o__wsplitpath_s
- _o__wtoi
- _o_acos
- _o_asin
- _o_atan
- _o_atan2
- _o_atof
- _o_atoi
- _o_bsearch
- _o_calloc
- _o_ceil
- _o_cos
- _o_cosh
- _o_exp
- _o_fclose
- _o_floor
- _o_fmod
- _o_fread
- _o_free
- _o_fseek
- _o_ftell
- _o_getenv
- _o_isalnum
- _o_isalpha
- _o_isdigit
- _o_isspace
- _o_isxdigit
- _o_log
- _o_malloc
- _o_modf
- _o_pow
- _o_qsort
- _o_setlocale
- _o_sin
- _o_sinh
- _o_sqrt
- _o_strcat_s
- _o_strcpy_s
- _o_strncpy_s
- _o_strtod
- _o_strtoul
- _o_tan
- _o_tanh
- _o_terminate
- _o_tolower
- _o_toupper
- _o_towlower
- _o_wcscat_s
- _o_wcscpy_s
- _o_wcsncat_s
- _o_wcsncpy_s
- _o_wcstoul

## KERNEL32.dll
- MapViewOfFileEx

**Total: 785 imports, 129 not implemented**
