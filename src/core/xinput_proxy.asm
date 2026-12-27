; x64 MASM jump stubs forwarding all 11 XINPUT1_3.dll exports to System32\XINPUT1_3.dll

EXTERN g_orig_XInputGetState:QWORD
EXTERN g_orig_XInputSetState:QWORD
EXTERN g_orig_XInputGetCapabilities:QWORD
EXTERN g_orig_XInputEnable:QWORD
EXTERN g_orig_XInputGetDSoundAudioDeviceGuids:QWORD
EXTERN g_orig_XInputGetBatteryInformation:QWORD
EXTERN g_orig_XInputGetKeystroke:QWORD
EXTERN g_orig_XInputOrdinal100:QWORD
EXTERN g_orig_XInputOrdinal101:QWORD
EXTERN g_orig_XInputOrdinal102:QWORD
EXTERN g_orig_XInputOrdinal103:QWORD

.code

Proxy_XInputGetState PROC
    jmp qword ptr [g_orig_XInputGetState]
Proxy_XInputGetState ENDP

Proxy_XInputSetState PROC
    jmp qword ptr [g_orig_XInputSetState]
Proxy_XInputSetState ENDP

Proxy_XInputGetCapabilities PROC
    jmp qword ptr [g_orig_XInputGetCapabilities]
Proxy_XInputGetCapabilities ENDP

Proxy_XInputEnable PROC
    jmp qword ptr [g_orig_XInputEnable]
Proxy_XInputEnable ENDP

Proxy_XInputGetDSoundAudioDeviceGuids PROC
    jmp qword ptr [g_orig_XInputGetDSoundAudioDeviceGuids]
Proxy_XInputGetDSoundAudioDeviceGuids ENDP

Proxy_XInputGetBatteryInformation PROC
    jmp qword ptr [g_orig_XInputGetBatteryInformation]
Proxy_XInputGetBatteryInformation ENDP

Proxy_XInputGetKeystroke PROC
    jmp qword ptr [g_orig_XInputGetKeystroke]
Proxy_XInputGetKeystroke ENDP

Proxy_XInputOrdinal100 PROC
    jmp qword ptr [g_orig_XInputOrdinal100]
Proxy_XInputOrdinal100 ENDP

Proxy_XInputOrdinal101 PROC
    jmp qword ptr [g_orig_XInputOrdinal101]
Proxy_XInputOrdinal101 ENDP

Proxy_XInputOrdinal102 PROC
    jmp qword ptr [g_orig_XInputOrdinal102]
Proxy_XInputOrdinal102 ENDP

Proxy_XInputOrdinal103 PROC
    jmp qword ptr [g_orig_XInputOrdinal103]
Proxy_XInputOrdinal103 ENDP

END
