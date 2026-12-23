/*
 * Lenovo CloudStorage X1 (BIOS 46.11) Safe Pre-Boot UEFI Setup Config Utility
 *
 * Runs once via UEFI BootNext before ExitBootServices(), when AMI "Setup"
 * (BS+NV, non-RT) variable is natively accessible through gRT->GetVariable /
 * gRT->SetVariable. Never touches raw SPI flash.
 *
 * Whitelisted offsets (verified against lenovo-x1-bios-46.11.bin IFR & JWSmi):
 *   0x153 : SCC eMMC Support (D28:F0)    [0x00=Disable, 0x01=Enable]
 *   0x620 : LAN Wakeup (Power Setting)   [0x00=Disabled, 0x01=Enabled]
 *   0x151 : Wake On Lan (Misc)           [0x00=Disable, 0x01=Enable]
 *   0x61F : Power Loss (Power Setting)   [0x00=Off, 0x01=On, 0x03=Last State]
 *   0x14F : State After G3 (Misc)        [0x00=S0/On, 0x01=S5/Off, 0x02=Last]
 *
 * Files on the same ESP partition (\EFI\lenovo_x1\):
 *   pending.cfg : optional ASCII key=hex lines (e.g. "0153=00\n", or "READONLY=1\n")
 *   state.cfg   : output snapshot of Setup size/attrs, current whitelisted values,
 *                 and execution result.
 */

#include <stdint.h>
#include <stddef.h>

typedef uint64_t UINTN;
typedef uint64_t EFI_STATUS;
typedef void    *EFI_HANDLE;
typedef uint16_t CHAR16;

#define EFI_SUCCESS           0ULL
#define EFI_FILE_MODE_READ    0x0000000000000001ULL
#define EFI_FILE_MODE_WRITE   0x0000000000000002ULL
#define EFI_FILE_MODE_CREATE  0x8000000000000000ULL
#define EFI_RESET_COLD        0U
#define EFI_RESET_WARM        1U

#define EXPECTED_SETUP_SIZE   1573U /* 0x625 bytes on Lenovo X1 BIOS 46.11 */

typedef struct {
    uint32_t Data1;
    uint16_t Data2;
    uint16_t Data3;
    uint8_t  Data4[8];
} EFI_GUID;

typedef struct {
    uint64_t Signature;
    uint32_t Revision;
    uint32_t HeaderSize;
    uint32_t CRC32;
    uint32_t Reserved;
} EFI_TABLE_HEADER;

typedef struct {
    EFI_TABLE_HEADER Hdr;
    void *GetTime;
    void *SetTime;
    void *GetWakeupTime;
    void *SetWakeupTime;
    void *SetVirtualAddressMap;
    void *ConvertPointer;
    EFI_STATUS (__attribute__((ms_abi)) *GetVariable)(
        CHAR16 *VariableName, EFI_GUID *VendorGuid,
        uint32_t *Attributes, UINTN *DataSize, void *Data);
    void *GetNextVariableName;
    EFI_STATUS (__attribute__((ms_abi)) *SetVariable)(
        CHAR16 *VariableName, EFI_GUID *VendorGuid,
        uint32_t Attributes, UINTN DataSize, void *Data);
    void *GetNextHighMonotonicCount;
    void (__attribute__((ms_abi)) *ResetSystem)(
        uint32_t ResetType, EFI_STATUS ResetStatus,
        UINTN DataSize, void *ResetData);
} EFI_RUNTIME_SERVICES;

typedef struct {
    EFI_TABLE_HEADER Hdr;
    void *RaiseTPL;
    void *RestoreTPL;
    void *AllocatePages;
    void *FreePages;
    void *GetMemoryMap;
    void *AllocatePool;
    void *FreePool;
    void *CreateEvent;
    void *SetTimer;
    void *WaitForEvent;
    void *SignalEvent;
    void *CloseEvent;
    void *CheckEvent;
    void *InstallProtocolInterface;
    void *ReinstallProtocolInterface;
    void *UninstallProtocolInterface;
    EFI_STATUS (__attribute__((ms_abi)) *HandleProtocol)(
        EFI_HANDLE Handle, EFI_GUID *Protocol, void **Interface);
    void *Reserved;
    void *RegisterProtocolNotify;
    void *LocateHandle;
    void *LocateDevicePath;
    void *InstallConfigurationTable;
    void *LoadImage;
    void *StartImage;
    void *Exit;
    void *UnloadImage;
    void *ExitBootServices;
    void *GetNextMonotonicCount;
    EFI_STATUS (__attribute__((ms_abi)) *Stall)(UINTN Microseconds);
} EFI_BOOT_SERVICES;

typedef struct {
    EFI_TABLE_HEADER      Hdr;
    CHAR16               *FirmwareVendor;
    uint32_t              FirmwareRevision;
    EFI_HANDLE            ConsoleInHandle;
    void                 *ConIn;
    EFI_HANDLE            ConsoleOutHandle;
    void                 *ConOut;
    EFI_HANDLE            StandardErrorHandle;
    void                 *StdErr;
    EFI_RUNTIME_SERVICES *RuntimeServices;
    EFI_BOOT_SERVICES    *BootServices;
} EFI_SYSTEM_TABLE;

typedef struct {
    uint32_t          Revision;
    EFI_HANDLE        ParentHandle;
    EFI_SYSTEM_TABLE *SystemTable;
    EFI_HANDLE        DeviceHandle;
} EFI_LOADED_IMAGE_PROTOCOL;

typedef struct _EFI_FILE_PROTOCOL EFI_FILE_PROTOCOL;
struct _EFI_FILE_PROTOCOL {
    uint64_t Revision;
    EFI_STATUS (__attribute__((ms_abi)) *Open)(
        EFI_FILE_PROTOCOL *This, EFI_FILE_PROTOCOL **NewHandle,
        CHAR16 *FileName, uint64_t OpenMode, uint64_t Attributes);
    EFI_STATUS (__attribute__((ms_abi)) *Close)(EFI_FILE_PROTOCOL *This);
    EFI_STATUS (__attribute__((ms_abi)) *Delete)(EFI_FILE_PROTOCOL *This);
    EFI_STATUS (__attribute__((ms_abi)) *Read)(
        EFI_FILE_PROTOCOL *This, UINTN *BufferSize, void *Buffer);
    EFI_STATUS (__attribute__((ms_abi)) *Write)(
        EFI_FILE_PROTOCOL *This, UINTN *BufferSize, void *Buffer);
    void *GetPosition;
    void *SetPosition;
    void *GetInfo;
    void *SetInfo;
    EFI_STATUS (__attribute__((ms_abi)) *Flush)(EFI_FILE_PROTOCOL *This);
};

typedef struct {
    uint64_t Revision;
    EFI_STATUS (__attribute__((ms_abi)) *OpenVolume)(
        void *This, EFI_FILE_PROTOCOL **Root);
} EFI_SIMPLE_FILE_SYSTEM_PROTOCOL;

/* Static buffers to keep stack tiny and avoid __chkstk_ms */
static uint8_t g_setup_buf[2048];
static uint8_t g_verify_buf[2048];
static char    g_pending_buf[1024];
static char    g_out_buf[1024];

static EFI_GUID gSetupGuid = {
    0xec87d643U, 0xeba4U, 0x4bb5U,
    {0xa1, 0xe5, 0x3f, 0x3e, 0x36, 0xb2, 0x0d, 0xa9}
};

static EFI_GUID gLoadedImageGuid = {
    0x5B1B31A1U, 0x9562U, 0x11d2U,
    {0x8E, 0x3F, 0x00, 0xA0, 0xC9, 0x69, 0x72, 0x3B}
};

static EFI_GUID gSimpleFsGuid = {
    0x964e5b22U, 0x6459U, 0x11d2U,
    {0x8e, 0x39, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b}
};

static int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static size_t append_str(char *dst, size_t pos, size_t max, const char *s) {
    while (*s && pos + 1 < max) dst[pos++] = *s++;
    dst[pos] = '\0';
    return pos;
}

static size_t append_hex(char *dst, size_t pos, size_t max, uint64_t val, int digits) {
    static const char hx[] = "0123456789ABCDEF";
    for (int i = digits - 1; i >= 0; i--) {
        if (pos + 1 < max) dst[pos++] = hx[(val >> (i * 4)) & 0xFU];
    }
    dst[pos] = '\0';
    return pos;
}

static size_t append_dec(char *dst, size_t pos, size_t max, uint64_t val) {
    char tmp[24];
    int n = 0;
    if (val == 0) tmp[n++] = '0';
    else {
        while (val > 0 && n < 22) {
            tmp[n++] = (char)('0' + (val % 10));
            val /= 10;
        }
    }
    while (n > 0 && pos + 1 < max) dst[pos++] = tmp[--n];
    dst[pos] = '\0';
    return pos;
}

static int is_whitelisted_write(uint32_t off, uint32_t val) {
    if (off == 0x153U) return (val == 0x00U || val == 0x01U);
    if (off == 0x620U) return (val == 0x00U || val == 0x01U);
    if (off == 0x151U) return (val == 0x00U || val == 0x01U);
    if (off == 0x61FU) return (val == 0x00U || val == 0x01U || val == 0x03U);
    if (off == 0x14FU) return (val == 0x00U || val == 0x01U || val == 0x02U);
    return 0;
}

static void write_state_file(EFI_FILE_PROTOCOL *root, const char *text, size_t len) {
    EFI_FILE_PROTOCOL *f = NULL;
    CHAR16 *path = (CHAR16 *)L"\\EFI\\lenovo_x1\\state.cfg";

    /* Remove old file first so no trailing bytes remain */
    if (root->Open(root, &f, path, EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE, 0) == EFI_SUCCESS && f) {
        f->Delete(f);
        f = NULL;
    }
    if (root->Open(root, &f, path, EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE, 0) == EFI_SUCCESS && f) {
        UINTN wlen = (UINTN)len;
        f->Write(f, &wlen, (void *)text);
        f->Flush(f);
        f->Close(f);
    }
}

EFI_STATUS __attribute__((ms_abi)) efi_main(EFI_HANDLE ImageHandle, EFI_SYSTEM_TABLE *SystemTable) {
    EFI_BOOT_SERVICES *BS = SystemTable->BootServices;
    EFI_RUNTIME_SERVICES *RT = SystemTable->RuntimeServices;

    EFI_LOADED_IMAGE_PROTOCOL *li = NULL;
    if (BS->HandleProtocol(ImageHandle, &gLoadedImageGuid, (void **)&li) != EFI_SUCCESS || !li) {
        return EFI_SUCCESS;
    }

    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *fs = NULL;
    if (BS->HandleProtocol(li->DeviceHandle, &gSimpleFsGuid, (void **)&fs) != EFI_SUCCESS || !fs) {
        return EFI_SUCCESS;
    }

    EFI_FILE_PROTOCOL *root = NULL;
    if (fs->OpenVolume(fs, &root) != EFI_SUCCESS || !root) {
        return EFI_SUCCESS;
    }

    /* 1. Read Setup NVRAM variable */
    uint32_t attrs = 0;
    UINTN setup_size = sizeof(g_setup_buf);
    EFI_STATUS st_get = RT->GetVariable((CHAR16 *)L"Setup", &gSetupGuid, &attrs, &setup_size, g_setup_buf);

    const char *result_tag = "OK_READONLY";
    EFI_STATUS st_set = EFI_SUCCESS;
    int changes_applied = 0;
    int pending_found = 0;
    int readonly_req = 0;
    int invalid_req = 0;

    /* 2. Check optional pending.cfg */
    EFI_FILE_PROTOCOL *pf = NULL;
    CHAR16 *pending_path = (CHAR16 *)L"\\EFI\\lenovo_x1\\pending.cfg";
    if (root->Open(root, &pf, pending_path, EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE, 0) == EFI_SUCCESS && pf) {
        pending_found = 1;
        UINTN rsz = sizeof(g_pending_buf) - 1;
        if (pf->Read(pf, &rsz, g_pending_buf) == EFI_SUCCESS) {
            g_pending_buf[rsz] = '\0';
        } else {
            g_pending_buf[0] = '\0';
        }
        /* Always consume pending.cfg so it never loops on next boot */
        pf->Delete(pf);
        pf = NULL;
    }

    if (st_get != EFI_SUCCESS) {
        result_tag = "ERR_GETVAR";
    } else if (setup_size != EXPECTED_SETUP_SIZE) {
        result_tag = "ERR_SIZE_MISMATCH";
    } else if (pending_found && g_pending_buf[0] != '\0') {
        /* Parse lines: "READONLY=1" or "<HEX_OFF>=<HEX_VAL>" */
        const char *p = g_pending_buf;
        while (*p) {
            while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
            if (!*p) break;
            if (*p == '#') {
                while (*p && *p != '\n') p++;
                continue;
            }
            if (p[0]=='R' && p[1]=='E' && p[2]=='A' && p[3]=='D' &&
                p[4]=='O' && p[5]=='N' && p[6]=='L' && p[7]=='Y') {
                readonly_req = 1;
                while (*p && *p != '\n') p++;
                continue;
            }
            /* Parse hex offset */
            uint32_t off = 0;
            int od = 0;
            while (*p && *p != '=' && *p != '\n' && *p != '\r') {
                int h = hex_val(*p);
                if (h < 0) { od = -1; break; }
                off = (off << 4) | (uint32_t)h;
                od++;
                p++;
            }
            if (od <= 0 || *p != '=') {
                invalid_req++;
                while (*p && *p != '\n') p++;
                continue;
            }
            p++; /* skip '=' */
            uint32_t val = 0;
            int vd = 0;
            while (*p && *p != '\n' && *p != '\r' && *p != ' ' && *p != '\t') {
                int h = hex_val(*p);
                if (h < 0) { vd = -1; break; }
                val = (val << 4) | (uint32_t)h;
                vd++;
                p++;
            }
            while (*p && *p != '\n') p++;

            if (vd <= 0 || !is_whitelisted_write(off, val)) {
                invalid_req++;
                continue;
            }
            if (!readonly_req && g_setup_buf[off] != (uint8_t)val) {
                g_setup_buf[off] = (uint8_t)val;
                changes_applied++;
            }
        }

        if (readonly_req) {
            result_tag = "OK_READONLY";
        } else if (invalid_req > 0 && changes_applied == 0) {
            result_tag = "ERR_INVALID_PENDING";
        } else if (changes_applied > 0) {
            st_set = RT->SetVariable((CHAR16 *)L"Setup", &gSetupGuid, attrs, setup_size, g_setup_buf);
            if (st_set != EFI_SUCCESS) {
                result_tag = "ERR_SETVAR";
            } else {
                /* Read back to verify persistence */
                UINTN vsz = sizeof(g_verify_buf);
                uint32_t vattrs = 0;
                EFI_STATUS st_v = RT->GetVariable((CHAR16 *)L"Setup", &gSetupGuid, &vattrs, &vsz, g_verify_buf);
                if (st_v == EFI_SUCCESS && vsz == EXPECTED_SETUP_SIZE) {
                    for (UINTN i = 0; i < vsz; i++) g_setup_buf[i] = g_verify_buf[i];
                    result_tag = "OK_WRITTEN";
                } else {
                    result_tag = "ERR_VERIFY";
                }
            }
        } else {
            result_tag = "OK_NOCHANGE";
        }
    }

    /* 3. Format state.cfg */
    size_t n = 0;
    n = append_str(g_out_buf, n, sizeof(g_out_buf), "RESULT=");
    n = append_str(g_out_buf, n, sizeof(g_out_buf), result_tag);
    n = append_str(g_out_buf, n, sizeof(g_out_buf), "\nGET_STATUS=0x");
    n = append_hex(g_out_buf, n, sizeof(g_out_buf), st_get, 16);
    n = append_str(g_out_buf, n, sizeof(g_out_buf), "\nSET_STATUS=0x");
    n = append_hex(g_out_buf, n, sizeof(g_out_buf), st_set, 16);
    n = append_str(g_out_buf, n, sizeof(g_out_buf), "\nSETUP_SIZE=");
    n = append_dec(g_out_buf, n, sizeof(g_out_buf), setup_size);
    n = append_str(g_out_buf, n, sizeof(g_out_buf), "\nSETUP_ATTR=0x");
    n = append_hex(g_out_buf, n, sizeof(g_out_buf), attrs, 8);
    n = append_str(g_out_buf, n, sizeof(g_out_buf), "\nCHANGES=");
    n = append_dec(g_out_buf, n, sizeof(g_out_buf), (uint64_t)changes_applied);
    n = append_str(g_out_buf, n, sizeof(g_out_buf), "\nINVALID=");
    n = append_dec(g_out_buf, n, sizeof(g_out_buf), (uint64_t)invalid_req);

    if (st_get == EFI_SUCCESS && setup_size == EXPECTED_SETUP_SIZE) {
        n = append_str(g_out_buf, n, sizeof(g_out_buf), "\n0153=0x");
        n = append_hex(g_out_buf, n, sizeof(g_out_buf), g_setup_buf[0x153], 2);
        n = append_str(g_out_buf, n, sizeof(g_out_buf), "\n0620=0x");
        n = append_hex(g_out_buf, n, sizeof(g_out_buf), g_setup_buf[0x620], 2);
        n = append_str(g_out_buf, n, sizeof(g_out_buf), "\n0151=0x");
        n = append_hex(g_out_buf, n, sizeof(g_out_buf), g_setup_buf[0x151], 2);
        n = append_str(g_out_buf, n, sizeof(g_out_buf), "\n061F=0x");
        n = append_hex(g_out_buf, n, sizeof(g_out_buf), g_setup_buf[0x61F], 2);
        n = append_str(g_out_buf, n, sizeof(g_out_buf), "\n014F=0x");
        n = append_hex(g_out_buf, n, sizeof(g_out_buf), g_setup_buf[0x14F], 2);
        n = append_str(g_out_buf, n, sizeof(g_out_buf), "\n061D=0x");
        n = append_hex(g_out_buf, n, sizeof(g_out_buf), g_setup_buf[0x61D], 2);
        n = append_str(g_out_buf, n, sizeof(g_out_buf), "\n0624=0x");
        n = append_hex(g_out_buf, n, sizeof(g_out_buf), g_setup_buf[0x624], 2);
    }
    n = append_str(g_out_buf, n, sizeof(g_out_buf), "\n");

    write_state_file(root, g_out_buf, n);
    root->Close(root);

    /* If we actually modified BIOS Setup, perform a cold reset so PEI/JWSmi
       re-initializes eMMC/WOL/PowerLoss immediately before entering fnOS.
       BootNext has already been cleared by firmware, so next boot enters fnOS. */
    if (changes_applied > 0 && st_set == EFI_SUCCESS) {
        BS->Stall(300000);
        RT->ResetSystem(EFI_RESET_COLD, EFI_SUCCESS, 0, NULL);
    }

    /* For read-only / no-change runs, return cleanly so UEFI Boot Manager
       immediately proceeds to BootOrder[0] (fnOS). */
    return EFI_SUCCESS;
}
