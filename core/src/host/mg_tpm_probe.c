/*
 * The TPM's probe, a step of megler_probe (mg_diag.c) and so of the Device screen's Probe: whether this device's TPM makes
 * a key for the app and attests it, found out without asking the user for anything and without showing anything. It is
 * the first question of compatibility reports signed by a key of each install's in the TPM, with the TPM's word for that
 * key, which a verifier could count and ban by device (docs/STATUS.md). Step by step, each line said as it is found with
 * the code Windows answered and how long it took:
 *
 *   1. the TPM as TPM Base Services see it (tbs.dll): Tbsi_GetDeviceInfo's version and interface -- firmware in the
 *      processor's TrustZone, a chip, an emulator -- and, through a TBS context, TPM2_GetCapability's fixed properties: the
 *      maker's four letters, its vendor string, the firmware's version and the specification's revision;
 *   2. the Platform Crypto Provider (ncrypt.dll, MS_PLATFORM_CRYPTO_PROVIDER) as the app may open it: its platform type,
 *      the kind and size of the endorsement keys, RSA and ECC (never the keys), their certificates -- each one's issuer and
 *      subject -- and the chain this device has for each, nothing fetched, up to a self-signed root or not;
 *   3. an attestation identity key (an RSA 2048 NCRYPT_PCP_IDENTITY_KEY) made, its identity binding read, and a credential
 *      for it made here with an endorsement key's public half, TPM2_MakeCredential's steps, then activated by the TPM: the
 *      secret coming back says the AIK and that endorsement key are one TPM's, which is how a verifier's own challenge
 *      would tie an AIK to an endorsement certificate (the RSA key first, then the ECC one: Windows 11 on an AMD firmware
 *      TPM opened neither, 0x80280084, as go-attestation's issue 479 found on STM and Nuvoton chips);
 *   4. a key made (RSA 2048, then ECDSA P-256), a SHA-256 digest signed with it, and its attestation by that AIK
 *      (NCryptCreateClaim, NCRYPT_CLAIM_AUTHORITY_AND_SUBJECT): the claim's kind and size, and who signed its TPM
 *      statements -- on that PC a key the claim carries, made for it, not the AIK given (told apart by their qualified
 *      names under the storage root key, which TBS reads);
 *   5. Windows' own AIK (the machine key "Windows AIK", whose certificate Microsoft issues), opened if the app may, its
 *      certificate's names and chain, and the RSA key's claim by it;
 *   6. every key it made deleted, and looked for again.
 *
 * Where Windows' own folder for an app's keys is closed to it, the keys are made again with the provider's alternate
 * storage location set to a folder of the app's data. Keys left by a probe that did not end are deleted first. Nothing is
 * sent anywhere. Serial numbers, public keys, thumbprints and the system's ids are never written: of a certificate of the
 * device's own, its issuer, and its subject with any long run of hex digits or of base64 taken out.
 *
 * ncrypt.dll, tbs.dll and crypt32.dll are loaded by name from system32 when the probe runs (as host/mg_kmt_probe.c loads
 * gdi32.dll): a Megler.exe that imported them would have to find them on every Windows it starts on. Windows alone;
 * elsewhere one line says so.
 */
#if defined(_WIN32) && !defined(MG_WP81)

/* (NCrypt's and the certificate store's declarations are the SDK's desktop partition's; they are all loaded by name.) */
#include <winapifamily.h>
#undef WINAPI_FAMILY
#define WINAPI_FAMILY WINAPI_FAMILY_DESKTOP_APP
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <wincrypt.h>
#include <bcrypt.h>
#include <ncrypt.h>
#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mg_host.h"

#define KEY_RSA L"Megler TPM probe RSA"
#define KEY_ECC L"Megler TPM probe ECC"
#define KEY_AIK L"Megler TPM probe AIK"

/*
 * NCryptCreateClaim's NCRYPT_CLAIM_AUTHORITY_AND_SUBJECT on a TPM: a key attestation statement ('KAST': version, platform,
 * header size, then the sizes of a binding, of the key's attestation and of the AIK's opaque blob, which follow in that
 * order), whose key attestation is PCP's own ('KADS': platform, header size, then the sizes of the TPM's statement, its
 * signature and the key's public blob).
 */
#define KEY_ATTESTATION_STATEMENT_MAGIC 0x5453414Bu
#define PCP_KEY_ATTESTATION_MAGIC 0x5344414Bu

typedef SECURITY_STATUS(WINAPI *fn_NCryptOpenStorageProvider)(NCRYPT_PROV_HANDLE *, LPCWSTR, DWORD);
typedef SECURITY_STATUS(WINAPI *fn_NCryptCreatePersistedKey)(NCRYPT_PROV_HANDLE, NCRYPT_KEY_HANDLE *, LPCWSTR, LPCWSTR, DWORD, DWORD);
typedef SECURITY_STATUS(WINAPI *fn_NCryptOpenKey)(NCRYPT_PROV_HANDLE, NCRYPT_KEY_HANDLE *, LPCWSTR, DWORD, DWORD);
typedef SECURITY_STATUS(WINAPI *fn_NCryptSetProperty)(NCRYPT_HANDLE, LPCWSTR, PBYTE, DWORD, DWORD);
typedef SECURITY_STATUS(WINAPI *fn_NCryptGetProperty)(NCRYPT_HANDLE, LPCWSTR, PBYTE, DWORD, DWORD *, DWORD);
typedef SECURITY_STATUS(WINAPI *fn_NCryptFinalizeKey)(NCRYPT_KEY_HANDLE, DWORD);
typedef SECURITY_STATUS(WINAPI *fn_NCryptDeleteKey)(NCRYPT_KEY_HANDLE, DWORD);
typedef SECURITY_STATUS(WINAPI *fn_NCryptFreeObject)(NCRYPT_HANDLE);
typedef SECURITY_STATUS(WINAPI *fn_NCryptSignHash)(NCRYPT_KEY_HANDLE, VOID *, PBYTE, DWORD, PBYTE, DWORD, DWORD *, DWORD);
typedef SECURITY_STATUS(WINAPI *fn_NCryptCreateClaim)(NCRYPT_KEY_HANDLE, NCRYPT_KEY_HANDLE, DWORD, NCryptBufferDesc *, PBYTE, DWORD, DWORD *, DWORD);

typedef UINT32(WINAPI *fn_Tbsi_GetDeviceInfo)(UINT32, PVOID);
typedef UINT32(WINAPI *fn_Tbsi_Context_Create)(const void *, void **);
typedef UINT32(WINAPI *fn_Tbsip_Context_Close)(void *);
typedef UINT32(WINAPI *fn_Tbsip_Submit_Command)(void *, UINT32, UINT32, const BYTE *, UINT32, BYTE *, UINT32 *);

typedef HCERTSTORE(WINAPI *fn_CertOpenStore)(LPCSTR, DWORD, HCRYPTPROV_LEGACY, DWORD, const void *);
typedef BOOL(WINAPI *fn_CertCloseStore)(HCERTSTORE, DWORD);
typedef PCCERT_CONTEXT(WINAPI *fn_CertEnumCertificatesInStore)(HCERTSTORE, PCCERT_CONTEXT);
typedef PCCERT_CONTEXT(WINAPI *fn_CertCreateCertificateContext)(DWORD, const BYTE *, DWORD);
typedef BOOL(WINAPI *fn_CertFreeCertificateContext)(PCCERT_CONTEXT);
typedef BOOL(WINAPI *fn_CertAddCertificateContextToStore)(HCERTSTORE, PCCERT_CONTEXT, DWORD, PCCERT_CONTEXT *);
typedef DWORD(WINAPI *fn_CertNameToStrW)(DWORD, PCERT_NAME_BLOB, DWORD, LPWSTR, DWORD);
typedef DWORD(WINAPI *fn_CertGetPublicKeyLength)(DWORD, PCERT_PUBLIC_KEY_INFO);
typedef PCERT_EXTENSION(WINAPI *fn_CertFindExtension)(LPCSTR, DWORD, CERT_EXTENSION *);
typedef BOOL(WINAPI *fn_CryptDecodeObjectEx)(DWORD, LPCSTR, const BYTE *, DWORD, DWORD, PCRYPT_DECODE_PARA, void *, DWORD *);
typedef BOOL(WINAPI *fn_CertGetCertificateChain)(HCERTCHAINENGINE, PCCERT_CONTEXT, LPFILETIME, HCERTSTORE, PCERT_CHAIN_PARA, DWORD, LPVOID,
                                                 PCCERT_CHAIN_CONTEXT *);
typedef VOID(WINAPI *fn_CertFreeCertificateChain)(PCCERT_CHAIN_CONTEXT);
typedef BOOL(WINAPI *fn_CertCompareCertificateName)(DWORD, PCERT_NAME_BLOB, PCERT_NAME_BLOB);

typedef struct tpm_probe {
    void(MG_HOSTCB *out)(const char *text, void *user);
    void *user;
    const char *data_dir;
    LARGE_INTEGER freq;
    HMODULE ncrypt, tbs, crypt32;

    fn_NCryptOpenStorageProvider NCryptOpenStorageProvider;
    fn_NCryptCreatePersistedKey NCryptCreatePersistedKey;
    fn_NCryptOpenKey NCryptOpenKey;
    fn_NCryptSetProperty NCryptSetProperty;
    fn_NCryptGetProperty NCryptGetProperty;
    fn_NCryptFinalizeKey NCryptFinalizeKey;
    fn_NCryptDeleteKey NCryptDeleteKey;
    fn_NCryptFreeObject NCryptFreeObject;
    fn_NCryptSignHash NCryptSignHash;
    fn_NCryptCreateClaim NCryptCreateClaim;

    fn_Tbsi_GetDeviceInfo Tbsi_GetDeviceInfo;
    fn_Tbsi_Context_Create Tbsi_Context_Create;
    fn_Tbsip_Context_Close Tbsip_Context_Close;
    fn_Tbsip_Submit_Command Tbsip_Submit_Command;

    fn_CertOpenStore CertOpenStore;
    fn_CertCloseStore CertCloseStore;
    fn_CertEnumCertificatesInStore CertEnumCertificatesInStore;
    fn_CertCreateCertificateContext CertCreateCertificateContext;
    fn_CertFreeCertificateContext CertFreeCertificateContext;
    fn_CertAddCertificateContextToStore CertAddCertificateContextToStore;
    fn_CertNameToStrW CertNameToStrW;
    fn_CertGetPublicKeyLength CertGetPublicKeyLength;
    fn_CertFindExtension CertFindExtension;
    fn_CryptDecodeObjectEx CryptDecodeObjectEx;
    fn_CertGetCertificateChain CertGetCertificateChain;
    fn_CertFreeCertificateChain CertFreeCertificateChain;
    fn_CertCompareCertificateName CertCompareCertificateName;

    NCRYPT_PROV_HANDLE prov;
    bool alternate;        /* keys go to the app's data folder (PCP_ALTERNATE_KEY_STORAGE_LOCATION) */
    wchar_t alt_dir[600];  /* that folder */
    /* The endorsement keys' public halves, used here and never written: RSA's as BCRYPT_RSAPUBLIC_BLOB, a P-256 one's point. */
    u8 ekpub[1100];
    DWORD ekpub_size;
    u8 ecc_x[32], ecc_y[32];
    bool ecc_ek;
    /* Certificates already described (their DER), so that one given by two properties is described once. */
    u8 *seen[8];
    DWORD seen_size[8];
    unsigned seen_count;
    unsigned made, gone;   /* keys made, keys deleted and not found again */
    /* The AIK's name (from its identity binding) and the storage root key's qualified name, to tell who signed a claim. */
    u8 aik_name[34], srk_qn[68];
    bool aik_named, srk_tried;
    u16 srk_qn_size;
} tpm_probe;

/* ---------------------------------------------------------------- words */

static void say(tpm_probe *t, const char *fmt, ...)
{
    char text[600];
    int n = snprintf(text, sizeof(text), "tpm: ");
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text + n, sizeof(text) - (size_t)n, fmt, ap);
    va_end(ap);
    t->out(text, t->user);
}

static LARGE_INTEGER clock_now(void)
{
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return c;
}

static unsigned ms_since(const tpm_probe *t, LARGE_INTEGER t0)
{
    LARGE_INTEGER c = clock_now();
    return (unsigned)((c.QuadPart - t0.QuadPart) * 1000 / (t->freq.QuadPart ? t->freq.QuadPart : 1));
}

/* A result code with a word for the usual ones: "0x80090016 no such key". */
typedef struct rc_text {
    char s[64];
} rc_text;

static rc_text rc(u32 code)
{
    static const struct { u32 code; const char *word; } words[] = {
        { 0x00000000u, "ok" },
        { 0x80070005u, "access denied" },
        { 0x80070002u, "file not found" },
        { 0x80070003u, "path not found" },
        { 0x8007007Eu, "module not found" },
        { 0x8007007Fu, "function not found" },
        { 0x80070057u, "invalid argument" },
        { 0x80090009u, "bad flags" },
        { 0x8009000Bu, "bad key state" },
        { 0x8009000Fu, "already there" },
        { 0x80090010u, "not permitted" },
        { 0x80090011u, "not found" },
        { 0x80090016u, "no such key" },
        { 0x80090020u, "internal error" },
        { 0x80090022u, "would need UI" },
        { 0x80090026u, "invalid handle" },
        { 0x80090027u, "invalid parameter" },
        { 0x80090028u, "buffer too small" },
        { 0x80090029u, "not supported" },
        { 0x80090030u, "device not ready" },
        { 0x80090035u, "no device" },
        { 0x80284001u, "TBS: internal error" },
        { 0x80284002u, "TBS: bad parameter" },
        { 0x80284004u, "TBS: invalid context" },
        { 0x80284005u, "TBS: buffer too small" },
        { 0x80284008u, "TBS: service not running" },
        { 0x8028400Fu, "TBS: no TPM" },
        { 0x80284010u, "TBS: service disabled" },
        { 0x80284012u, "TBS: access denied" },
        { 0x80280400u, "TBS blocks that TPM command for this caller" },
        { 0x80290403u, "PCP: invalid parameter" },
        { 0x80290404u, "PCP: flag not supported" },
        { 0x80290405u, "PCP: not supported" },
        { 0x80290407u, "PCP: internal error" },
        { 0x80290408u, "PCP: authentication failed" },
        { 0x8029040Cu, "PCP: validation failed" },
        { 0x80290419u, "PCP: not an AIK" },
        { 0x8029041Fu, "PCP: RSA keys blocked (Infineon's ROCA)" },
    };
    rc_text r;
    size_t i;
    const char *word = (code & 0xFFFFF000u) == 0x80280000u ? "the TPM's own error" : NULL;
    for (i = 0; i < sizeof(words) / sizeof(words[0]); i++)
        if (words[i].code == code) word = words[i].word;
    if (word) snprintf(r.s, sizeof(r.s), "0x%08X %s", (unsigned)code, word);
    else snprintf(r.s, sizeof(r.s), "0x%08X", (unsigned)code);
    return r;
}

static void narrow_into(const wchar_t *w, char *out, size_t size)
{
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, out, (int)size, NULL, NULL);
    if (n <= 0) out[0] = 0;
    out[size - 1] = 0;
}

/*
 * A name of a certificate of the device's own with what could tell one device from another taken out: any run of 12 hex
 * digits or more, and any run of 16 base64 characters or more with two digits and both cases in it (and its padding):
 * "<id left out>".
 */
static void scrub(char *s)
{
    char out[600];
    size_t i = 0, o = 0, n = strlen(s);
    while (i < n && o + 20 < sizeof(out)) {
        size_t hex = 0, b64 = 0, digits = 0, upper = 0, lower = 0;
        char c;
        while (i + hex < n && isxdigit((unsigned char)s[i + hex])) hex++;
        for (; i + b64 < n && (isalnum((unsigned char)(c = s[i + b64])) || c == '+' || c == '/'); b64++) {
            digits += c >= '0' && c <= '9';
            upper += c >= 'A' && c <= 'Z';
            lower += c >= 'a' && c <= 'z';
        }
        if (hex >= 12) {
            o += (size_t)snprintf(out + o, sizeof(out) - o, "<id left out>");
            i += hex;
        } else if (b64 >= 16 && digits >= 2 && upper && lower) {
            int pad;
            o += (size_t)snprintf(out + o, sizeof(out) - o, "<id left out>");
            i += b64;
            for (pad = 0; pad < 2 && i < n && s[i] == '='; pad++) i++; /* its padding */
        } else {
            out[o++] = s[i++];
        }
    }
    out[o] = 0;
    memcpy(s, out, o + 1);
}

/* ---------------------------------------------------------------- loading */

static FARPROC proc(HMODULE m, const char *name) { return m ? GetProcAddress(m, name) : NULL; }

static void load(tpm_probe *t)
{
    t->ncrypt = LoadLibraryExW(L"ncrypt.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    t->tbs = LoadLibraryExW(L"tbs.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    t->crypt32 = LoadLibraryExW(L"crypt32.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
#define LOAD(m, name) t->name = (fn_##name)(void *)proc(t->m, #name)
    LOAD(ncrypt, NCryptOpenStorageProvider);
    LOAD(ncrypt, NCryptCreatePersistedKey);
    LOAD(ncrypt, NCryptOpenKey);
    LOAD(ncrypt, NCryptSetProperty);
    LOAD(ncrypt, NCryptGetProperty);
    LOAD(ncrypt, NCryptFinalizeKey);
    LOAD(ncrypt, NCryptDeleteKey);
    LOAD(ncrypt, NCryptFreeObject);
    LOAD(ncrypt, NCryptSignHash);
    LOAD(ncrypt, NCryptCreateClaim);
    LOAD(tbs, Tbsi_GetDeviceInfo);
    LOAD(tbs, Tbsi_Context_Create);
    LOAD(tbs, Tbsip_Context_Close);
    LOAD(tbs, Tbsip_Submit_Command);
    LOAD(crypt32, CertOpenStore);
    LOAD(crypt32, CertCloseStore);
    LOAD(crypt32, CertEnumCertificatesInStore);
    LOAD(crypt32, CertCreateCertificateContext);
    LOAD(crypt32, CertFreeCertificateContext);
    LOAD(crypt32, CertAddCertificateContextToStore);
    LOAD(crypt32, CertNameToStrW);
    LOAD(crypt32, CertGetPublicKeyLength);
    LOAD(crypt32, CertFindExtension);
    LOAD(crypt32, CryptDecodeObjectEx);
    LOAD(crypt32, CertGetCertificateChain);
    LOAD(crypt32, CertFreeCertificateChain);
    LOAD(crypt32, CertCompareCertificateName);
#undef LOAD
    say(t, "ncrypt.dll %s%s, tbs.dll %s, crypt32.dll %s", t->ncrypt ? "loaded" : "NOT loaded",
        t->ncrypt && !t->NCryptCreateClaim ? " (without NCryptCreateClaim)" : "", t->tbs ? "loaded" : "NOT loaded",
        t->crypt32 && t->CertGetCertificateChain ? "loaded" : "NOT loaded");
}

static bool have_ncrypt(const tpm_probe *t)
{
    return t->NCryptOpenStorageProvider && t->NCryptCreatePersistedKey && t->NCryptOpenKey && t->NCryptSetProperty && t->NCryptGetProperty &&
           t->NCryptFinalizeKey && t->NCryptDeleteKey && t->NCryptFreeObject && t->NCryptSignHash;
}

static bool have_crypt32(const tpm_probe *t)
{
    return t->CertOpenStore && t->CertCloseStore && t->CertEnumCertificatesInStore && t->CertCreateCertificateContext &&
           t->CertFreeCertificateContext && t->CertAddCertificateContextToStore && t->CertNameToStrW && t->CertGetPublicKeyLength &&
           t->CertFindExtension && t->CryptDecodeObjectEx && t->CertGetCertificateChain && t->CertFreeCertificateChain &&
           t->CertCompareCertificateName;
}

/* ---------------------------------------------------------------- 1. TPM Base Services */

static u32 be32(const u8 *p) { return ((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | p[3]; }
static u16 be16(const u8 *p) { return (u16)((p[0] << 8) | p[1]); }
static void put16(u8 *p, u32 v) { p[0] = (u8)(v >> 8), p[1] = (u8)v; }
static void put32(u8 *p, u32 v) { p[0] = (u8)(v >> 24), p[1] = (u8)(v >> 16), p[2] = (u8)(v >> 8), p[3] = (u8)v; }

/* The maker's four letters as the TCG's vendor list has them, and what kind of TPM a maker's is. */
static const char *maker_kind(const char *id)
{
    static const char *const firmware[] = { "INTC", "AMD", "MSFT", "QCOM" };
    static const char *const chips[] = { "IFX", "NTC", "STM", "ATML", "NTZ", "NSM", "SNS", "TXN", "WEC", "SMSC", "BRCM" };
    size_t i;
    for (i = 0; i < sizeof(firmware) / sizeof(firmware[0]); i++)
        if (!strcmp(id, firmware[i])) return "a firmware TPM";
    for (i = 0; i < sizeof(chips) / sizeof(chips[0]); i++)
        if (!strcmp(id, chips[i])) return "a TPM chip";
    if (!strcmp(id, "IBM")) return "a software TPM";
    return "a maker this probe does not know";
}

static void four_chars(u32 v, char *out)
{
    int i, n = 0;
    for (i = 0; i < 4; i++) {
        char c = (char)(v >> (24 - 8 * i));
        if (c >= 0x20 && c < 0x7F) out[n++] = c;
    }
    while (n > 0 && out[n - 1] == ' ') n--;
    out[n] = 0;
}

static void step_tbs(tpm_probe *t)
{
    struct { UINT32 structVersion, tpmVersion, tpmInterfaceType, tpmImpRevision; } info;
    static const char *const ifaces[] = { "of an interface it does not say", "TPM 1.2's port or memory-mapped interface",
                                          "firmware in the processor's TrustZone", "hardware (a chip, or firmware behind the chipset)",
                                          "a software emulator", "a chip on a simple peripheral bus" };
    LARGE_INTEGER t0 = clock_now();
    UINT32 r;
    if (!t->Tbsi_GetDeviceInfo) {
        say(t, "1. TPM Base Services: tbs.dll %s", t->tbs ? "lacks Tbsi_GetDeviceInfo" : "did not load");
        return;
    }
    memset(&info, 0, sizeof(info));
    r = t->Tbsi_GetDeviceInfo((UINT32)sizeof(info), &info);
    if (r) {
        say(t, "1. Tbsi_GetDeviceInfo %s (%u ms): Windows has no TPM for the app", rc(r).s, ms_since(t, t0));
        return;
    }
    say(t, "1. Tbsi_GetDeviceInfo %s (%u ms): TPM %s, %s, implementation revision %u", rc(r).s, ms_since(t, t0),
        info.tpmVersion == 2 ? "2.0" : info.tpmVersion == 1 ? "1.2" : "of an unknown version",
        info.tpmInterfaceType < sizeof(ifaces) / sizeof(ifaces[0]) ? ifaces[info.tpmInterfaceType] : ifaces[0], (unsigned)info.tpmImpRevision);
    if (info.tpmVersion != 2) return;
    if (t->Tbsi_Context_Create && t->Tbsip_Submit_Command && t->Tbsip_Context_Close) {
        /* TPM2_GetCapability(TPM_CAP_TPM_PROPERTIES, TPM_PT_FAMILY_INDICATOR, 13): the fixed properties up to the firmware's version. */
        static const u8 cmd[22] = { 0x80, 0x01, 0, 0, 0, 22, 0, 0, 0x01, 0x7A, 0, 0, 0, 6, 0, 0, 0x01, 0x00, 0, 0, 0, 13 };
        struct { UINT32 version, flags; } params = { 2, 4 /* includeTpm20 */ };
        void *ctx = NULL;
        u8 resp[512];
        UINT32 n = sizeof(resp);
        t0 = clock_now();
        r = t->Tbsi_Context_Create(&params, &ctx);
        if (r) {
            say(t, "   Tbsi_Context_Create %s (%u ms): no TPM commands of the app's own", rc(r).s, ms_since(t, t0));
            return;
        }
        r = t->Tbsip_Submit_Command(ctx, 0, 200, cmd, sizeof(cmd), resp, &n);
        t->Tbsip_Context_Close(ctx);
        if (r || n < 19) {
            say(t, "   TPM2_GetCapability through TBS %s, %u bytes (%u ms)", rc(r).s, (unsigned)n, ms_since(t, t0));
        } else if (be32(resp + 6)) {
            say(t, "   TPM2_GetCapability through TBS: the TPM answers 0x%03X (%u ms)", (unsigned)be32(resp + 6), ms_since(t, t0));
        } else {
            u32 count = be32(resp + 15), i, level = 0, revision = 0, year = 0, fw1 = 0, fw2 = 0;
            char maker[8] = "", vendor[20] = "";
            for (i = 0; i < count && 19 + 8 * i + 8 <= n; i++) {
                u32 prop = be32(resp + 19 + 8 * i), value = be32(resp + 23 + 8 * i);
                char four[8];
                switch (prop) {
                case 0x101: level = value; break;
                case 0x102: revision = value; break;
                case 0x104: year = value; break;
                case 0x105: four_chars(value, maker); break;
                case 0x106: case 0x107: case 0x108: case 0x109:
                    four_chars(value, four);
                    strncat(vendor, four, sizeof(vendor) - strlen(vendor) - 1);
                    break;
                case 0x10B: fw1 = value; break;
                case 0x10C: fw2 = value; break;
                default: break;
                }
            }
            say(t, "   TPM2_GetCapability through TBS (%u ms): maker \"%s\" (%s), vendor \"%s\", firmware %u.%u.%u.%u, specification level %u revision %u.%02u of %u",
                ms_since(t, t0), maker, maker_kind(maker), vendor, (unsigned)(fw1 >> 16), (unsigned)(fw1 & 0xFFFF), (unsigned)(fw2 >> 16),
                (unsigned)(fw2 & 0xFFFF), (unsigned)level, (unsigned)(revision / 100), (unsigned)(revision % 100), (unsigned)year);
        }
    }
}

/* ---------------------------------------------------------------- certificates */

static void name_of(tpm_probe *t, CERT_NAME_BLOB *blob, char *out, size_t size)
{
    wchar_t w[512];
    w[0] = 0;
    t->CertNameToStrW(X509_ASN_ENCODING, blob, CERT_X500_NAME_STR | CERT_NAME_STR_REVERSE_FLAG, w, 512);
    narrow_into(w, out, size);
}

/* Where a certificate says its issuer's certificate is (authority information access), as scheme and host alone. */
static void issuer_url(tpm_probe *t, PCCERT_CONTEXT c, char *out, size_t size)
{
    PCERT_EXTENSION ext = t->CertFindExtension(szOID_AUTHORITY_INFO_ACCESS, c->pCertInfo->cExtension, c->pCertInfo->rgExtension);
    DWORD cb = 0, i;
    CERT_AUTHORITY_INFO_ACCESS *aia;
    out[0] = 0;
    if (!ext || !t->CryptDecodeObjectEx(X509_ASN_ENCODING, X509_AUTHORITY_INFO_ACCESS, ext->Value.pbData, ext->Value.cbData, 0, NULL, NULL, &cb)) return;
    aia = (CERT_AUTHORITY_INFO_ACCESS *)malloc(cb);
    if (aia && t->CryptDecodeObjectEx(X509_ASN_ENCODING, X509_AUTHORITY_INFO_ACCESS, ext->Value.pbData, ext->Value.cbData, 0, NULL, aia, &cb)) {
        for (i = 0; i < aia->cAccDescr && !out[0]; i++) {
            CERT_ACCESS_DESCRIPTION *d = &aia->rgAccDescr[i];
            if (!strcmp(d->pszAccessMethod, szOID_PKIX_CA_ISSUERS) && d->AccessLocation.dwAltNameChoice == CERT_ALT_NAME_URL) {
                char url[400], *host_end;
                narrow_into(d->AccessLocation.pwszURL, url, sizeof(url));
                host_end = strstr(url, "://");
                host_end = host_end ? strchr(host_end + 3, '/') : NULL;
                if (host_end) host_end[1] = 0;
                snprintf(out, size, "%s", url);
            }
        }
    }
    free(aia);
}

/* One certificate's names, key kind and issuer's place; `own`: the device's own (its subject scrubbed). */
static void describe_cert(tpm_probe *t, const char *what, PCCERT_CONTEXT c, bool own)
{
    char issuer[400], subject[400], url[400];
    const char *alg = c->pCertInfo->SubjectPublicKeyInfo.Algorithm.pszObjId;
    unsigned bits = (unsigned)t->CertGetPublicKeyLength(X509_ASN_ENCODING, &c->pCertInfo->SubjectPublicKeyInfo);
    name_of(t, &c->pCertInfo->Issuer, issuer, sizeof(issuer));
    name_of(t, &c->pCertInfo->Subject, subject, sizeof(subject));
    if (own) scrub(subject);
    issuer_url(t, c, url, sizeof(url));
    say(t, "   %s: %s %u, issuer \"%s\", subject \"%s\"%s%s", what,
        !strcmp(alg, szOID_RSA_RSA) ? "RSA" : !strcmp(alg, szOID_ECC_PUBLIC_KEY) ? "ECC" : alg, bits, issuer, subject,
        url[0] ? ", its issuer's certificate at " : "", url);
}

/* The chain this device builds for a certificate with `pool`'s certificates beside its own stores, nothing fetched. */
static void describe_chain(tpm_probe *t, const char *what, PCCERT_CONTEXT leaf, HCERTSTORE pool)
{
    CERT_CHAIN_PARA para;
    PCCERT_CHAIN_CONTEXT chain = NULL;
    LARGE_INTEGER t0 = clock_now();
    DWORD flags = CERT_CHAIN_DISABLE_AIA | CERT_CHAIN_DISABLE_AUTH_ROOT_AUTO_UPDATE;
    memset(&para, 0, sizeof(para));
    para.cbSize = sizeof(para);
    if (!t->CertGetCertificateChain(NULL, leaf, NULL, pool, &para, flags, NULL, &chain) || !chain || !chain->cChain) {
        say(t, "   %s: its chain could not be built: %s", what, rc((u32)GetLastError()).s);
        if (chain) t->CertFreeCertificateChain(chain);
        return;
    } else {
        PCERT_SIMPLE_CHAIN simple = chain->rgpChain[0];
        DWORD n = simple->cElement, i, status = chain->TrustStatus.dwErrorStatus;
        PCCERT_CONTEXT last = simple->rgpElement[n - 1]->pCertContext;
        bool rooted = t->CertCompareCertificateName(X509_ASN_ENCODING, &last->pCertInfo->Issuer, &last->pCertInfo->Subject) != FALSE;
        say(t, "   %s: its chain here, nothing fetched (%u ms): %u certificate%s, %s; Windows' verdict 0x%X%s%s", what, ms_since(t, t0), (unsigned)n,
            n == 1 ? "" : "s", rooted ? "COMPLETE to a self-signed root" : "INCOMPLETE: the issuer's certificate is not on the device",
            (unsigned)status, (status & CERT_TRUST_IS_UNTRUSTED_ROOT) ? " (a root Windows does not trust)" : "",
            (status & CERT_TRUST_IS_PARTIAL_CHAIN) ? " (partial chain)" : "");
        for (i = 1; i < n; i++) {
            char subject[400];
            name_of(t, &simple->rgpElement[i]->pCertContext->pCertInfo->Subject, subject, sizeof(subject));
            say(t, "       %u: \"%s\"", (unsigned)i, subject);
        }
    }
    t->CertFreeCertificateChain(chain);
}

/* One certificate of a property: described unless an earlier property gave it, put in `pool` and, the device's own, `leaves`. */
static void take_cert(tpm_probe *t, PCCERT_CONTEXT c, const char *what, unsigned n, const char *name, bool own, HCERTSTORE pool,
                      HCERTSTORE leaves)
{
    char label[96];
    unsigned i;
    for (i = 0; i < t->seen_count; i++)
        if (t->seen_size[i] == c->cbCertEncoded && !memcmp(t->seen[i], c->pbCertEncoded, c->cbCertEncoded)) {
            say(t, "   %s %u (%s): the same certificate as above", what, n, name);
            return;
        }
    if (t->seen_count < sizeof(t->seen) / sizeof(t->seen[0]) && (t->seen[t->seen_count] = (u8 *)malloc(c->cbCertEncoded)) != NULL) {
        memcpy(t->seen[t->seen_count], c->pbCertEncoded, c->cbCertEncoded);
        t->seen_size[t->seen_count++] = c->cbCertEncoded;
    }
    snprintf(label, sizeof(label), "%s %u (%s)", what, n, name);
    describe_cert(t, label, c, own);
    t->CertAddCertificateContextToStore(pool, c, CERT_STORE_ADD_USE_EXISTING, NULL);
    if (leaves) t->CertAddCertificateContextToStore(leaves, c, CERT_STORE_ADD_USE_EXISTING, NULL);
}

/*
 * A certificate property of the provider or a key: an HCERTSTORE (the endorsement key's), or certificates DER-encoded one
 * after another. Each is described, put in `pool` for the chains, and the device's own ones in `leaves`. How many.
 */
static unsigned property_certs(tpm_probe *t, NCRYPT_HANDLE h, const wchar_t *prop, const char *what, bool own, HCERTSTORE pool,
                               HCERTSTORE leaves)
{
    DWORD cb = 0;
    SECURITY_STATUS s = t->NCryptGetProperty(h, prop, NULL, 0, &cb, 0);
    unsigned count = 0;
    char name[64];
    narrow_into(prop, name, sizeof(name));
    if (s || !cb) {
        say(t, "   %s (%s): %s", what, name, s ? rc((u32)s).s : "empty");
        return 0;
    }
    if (cb == sizeof(HCERTSTORE)) {
        HCERTSTORE store = NULL;
        PCCERT_CONTEXT c = NULL;
        s = t->NCryptGetProperty(h, prop, (PBYTE)&store, sizeof(store), &cb, 0);
        if (s || !store) {
            say(t, "   %s (%s): %s", what, name, rc((u32)s).s);
            return 0;
        }
        while ((c = t->CertEnumCertificatesInStore(store, c)) != NULL) take_cert(t, c, what, ++count, name, own, pool, leaves);
        t->CertCloseStore(store, 0);
    } else {
        u8 *der = (u8 *)malloc(cb);
        DWORD at = 0;
        if (der && !(s = t->NCryptGetProperty(h, prop, der, cb, &cb, 0))) {
            while (at + 4 <= cb && der[at] == 0x30) {
                DWORD len = der[at + 1], head = 2;
                PCCERT_CONTEXT c;
                if (len & 0x80) {
                    DWORD k, bytes = len & 0x7F;
                    if (bytes > 3 || at + 2 + bytes > cb) break;
                    for (len = 0, k = 0; k < bytes; k++) len = (len << 8) | der[at + 2 + k];
                    head += bytes;
                }
                if (at + head + len > cb) break;
                c = t->CertCreateCertificateContext(X509_ASN_ENCODING, der + at, head + len);
                if (c) {
                    take_cert(t, c, what, ++count, name, own, pool, leaves);
                    t->CertFreeCertificateContext(c);
                }
                at += head + len;
            }
        }
        if (!count) say(t, "   %s (%s): %s, %u bytes, no certificate read from them", what, name, rc((u32)s).s, (unsigned)cb);
        free(der);
    }
    return count;
}

/* Windows' stores of TPM makers' certificates, where they were installed (TrustedTpm.cab): into `pool`. */
static void tpm_stores(tpm_probe *t, HCERTSTORE pool)
{
    static const wchar_t *const names[] = { L"TrustedTpm_RootCA", L"TrustedTpm_IntermediateCA" };
    size_t i;
    for (i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        HCERTSTORE store = t->CertOpenStore(CERT_STORE_PROV_SYSTEM_W, 0, 0,
                                            CERT_SYSTEM_STORE_LOCAL_MACHINE | CERT_STORE_READONLY_FLAG | CERT_STORE_OPEN_EXISTING_FLAG, names[i]);
        char name[64];
        unsigned count = 0;
        narrow_into(names[i], name, sizeof(name));
        if (store) {
            PCCERT_CONTEXT c = NULL;
            while ((c = t->CertEnumCertificatesInStore(store, c)) != NULL) {
                t->CertAddCertificateContextToStore(pool, c, CERT_STORE_ADD_USE_EXISTING, NULL);
                count++;
            }
            t->CertCloseStore(store, 0);
            say(t, "   Windows' store %s: %u certificates of TPM makers", name, count);
        } else {
            say(t, "   Windows' store %s: not here (%s)", name, rc((u32)GetLastError()).s);
        }
    }
}

/* ---------------------------------------------------------------- 2. the Platform Crypto Provider */

static void string_property(tpm_probe *t, NCRYPT_HANDLE h, const wchar_t *prop, char *out, size_t size)
{
    wchar_t w[300];
    DWORD cb = 0;
    SECURITY_STATUS s = t->NCryptGetProperty(h, prop, (PBYTE)w, sizeof(w) - sizeof(wchar_t), &cb, 0);
    if (s) {
        snprintf(out, size, "(%s)", rc((u32)s).s);
        return;
    }
    w[cb / sizeof(wchar_t)] = 0;
    narrow_into(w, out, size);
}

static bool step_provider(tpm_probe *t)
{
    LARGE_INTEGER t0 = clock_now();
    SECURITY_STATUS s = t->NCryptOpenStorageProvider(&t->prov, MS_PLATFORM_CRYPTO_PROVIDER, 0);
    char platform[300], version[100];
    DWORD cb = 0;
    say(t, "2. NCryptOpenStorageProvider(Microsoft Platform Crypto Provider) %s (%u ms)", rc((u32)s).s, ms_since(t, t0));
    if (s) {
        t->prov = 0;
        return false;
    }
    string_property(t, t->prov, NCRYPT_PCP_PLATFORM_TYPE_PROPERTY, platform, sizeof(platform));
    string_property(t, t->prov, NCRYPT_PCP_PROVIDER_VERSION_PROPERTY, version, sizeof(version));
    say(t, "   platform type \"%s\", provider version \"%s\"", platform, version);
    t0 = clock_now();
    s = t->NCryptGetProperty(t->prov, NCRYPT_PCP_EKPUB_PROPERTY, t->ekpub, sizeof(t->ekpub), &cb, 0);
    if (!s && cb >= sizeof(BCRYPT_RSAKEY_BLOB) && ((BCRYPT_RSAKEY_BLOB *)t->ekpub)->Magic == BCRYPT_RSAPUBLIC_MAGIC) {
        t->ekpub_size = cb;
        say(t, "   endorsement key: RSA %u, its public half readable (PCP_EKPUB %s, %u ms; not written here)",
            (unsigned)((BCRYPT_RSAKEY_BLOB *)t->ekpub)->BitLength, rc((u32)s).s, ms_since(t, t0));
    } else {
        say(t, "   endorsement key: PCP_EKPUB %s, %u bytes%s (%u ms)", rc((u32)s).s, (unsigned)cb, s ? "" : ", not an RSA key's", ms_since(t, t0));
    }
    /* The ECC endorsement key, which Windows may activate with instead (a BCRYPT_ECCFULLKEY_BLOB: its curve, then its point). */
    {
        u8 blob[600];
        const BCRYPT_ECCFULLKEY_BLOB *full = (const BCRYPT_ECCFULLKEY_BLOB *)blob;
        cb = 0;
        t0 = clock_now();
        s = t->NCryptGetProperty(t->prov, NCRYPT_PCP_ECC_EKPUB_PROPERTY, blob, sizeof(blob), &cb, 0);
        if (!s && cb >= sizeof(*full) && full->cbFieldLength == 32) {
            DWORD at = (DWORD)sizeof(*full) + 5 * full->cbFieldLength + full->cbSubgroupOrder + full->cbCofactor + full->cbSeed;
            if (at + 64 <= cb) {
                memcpy(t->ecc_x, blob + at, 32);
                memcpy(t->ecc_y, blob + at + 32, 32);
                t->ecc_ek = true;
            }
        }
        if (t->ecc_ek) say(t, "   endorsement key: ECC, a 256-bit curve, its public half readable (PCP_ECC_EKPUB %s, %u ms; not written here)", rc((u32)s).s, ms_since(t, t0));
        else say(t, "   ECC endorsement key: PCP_ECC_EKPUB %s, %u bytes (%u ms)", rc((u32)s).s, (unsigned)cb, ms_since(t, t0));
    }
    return true;
}

static void step_ek_certificates(tpm_probe *t)
{
    HCERTSTORE pool, leaves;
    PCCERT_CONTEXT c = NULL;
    unsigned count = 0;
    LARGE_INTEGER t0 = clock_now();
    if (!have_crypt32(t)) {
        say(t, "   the endorsement key's certificates: crypt32.dll lacks what reading them takes");
        return;
    }
    pool = t->CertOpenStore(CERT_STORE_PROV_MEMORY, 0, 0, 0, NULL);
    leaves = t->CertOpenStore(CERT_STORE_PROV_MEMORY, 0, 0, 0, NULL);
    if (!pool || !leaves) {
        if (pool) t->CertCloseStore(pool, 0);
        if (leaves) t->CertCloseStore(leaves, 0);
        return;
    }
    count += property_certs(t, t->prov, NCRYPT_PCP_EKCERT_PROPERTY, "endorsement certificate", true, pool, leaves);
    count += property_certs(t, t->prov, NCRYPT_PCP_ECC_EKCERT_PROPERTY, "ECC endorsement certificate", true, pool, leaves);
    count += property_certs(t, t->prov, NCRYPT_PCP_EKNVCERT_PROPERTY, "endorsement certificate in the TPM's memory", true, pool, leaves);
    count += property_certs(t, t->prov, NCRYPT_PCP_ECC_EKNVCERT_PROPERTY, "ECC endorsement certificate in the TPM's memory", true, pool, leaves);
    property_certs(t, t->prov, L"PCP_INTERMEDIATE_CA_EKCERT", "intermediate CA certificate", false, pool, NULL);
    tpm_stores(t, pool);
    say(t, "   %u endorsement certificate%s (%u ms)", count, count == 1 ? "" : "s", ms_since(t, t0));
    count = 0;
    while ((c = t->CertEnumCertificatesInStore(leaves, c)) != NULL) {
        char what[48];
        snprintf(what, sizeof(what), "endorsement certificate %u", ++count);
        describe_chain(t, what, c, pool);
    }
    t->CertCloseStore(leaves, 0);
    t->CertCloseStore(pool, 0);
}

/* ---------------------------------------------------------------- keys */

/* Keys an earlier probe made and did not delete (a probe ended in the middle): deleted before anything is made. */
static void step_leftovers(tpm_probe *t)
{
    static const wchar_t *const names[] = { KEY_RSA, KEY_ECC, KEY_AIK };
    size_t i;
    for (i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        NCRYPT_KEY_HANDLE k = 0;
        if (!t->NCryptOpenKey(t->prov, &k, names[i], 0, NCRYPT_SILENT_FLAG)) {
            char name[64];
            SECURITY_STATUS s = t->NCryptDeleteKey(k, 0);
            if (s) t->NCryptFreeObject(k);
            narrow_into(names[i], name, sizeof(name));
            say(t, "   a key an earlier probe left, \"%s\", deleted: %s", name, rc((u32)s).s);
        }
    }
}

/* The app's data folder as the provider's alternate storage location, made the provider's from now on. */
static bool use_alternate(tpm_probe *t)
{
    wchar_t dir[520];
    SECURITY_STATUS s;
    if (t->alternate || !t->data_dir || !t->data_dir[0]) return false;
    if (MultiByteToWideChar(CP_UTF8, 0, t->data_dir, -1, dir, 500) <= 0) return false;
    _snwprintf(t->alt_dir, sizeof(t->alt_dir) / sizeof(t->alt_dir[0]) - 1, L"%ls\\tpm-probe", dir);
    t->alt_dir[sizeof(t->alt_dir) / sizeof(t->alt_dir[0]) - 1] = 0;
    {
        wchar_t *p;
        for (p = t->alt_dir; *p; p++)
            if (*p == L'/') *p = L'\\';
    }
    CreateDirectoryW(t->alt_dir, NULL);
    s = t->NCryptSetProperty(t->prov, NCRYPT_PCP_ALTERNATE_KEY_STORAGE_LOCATION_PROPERTY, (PBYTE)t->alt_dir,
                             (DWORD)((wcslen(t->alt_dir) + 1) * sizeof(wchar_t)), 0);
    say(t, "   the app's data folder as the provider's place for keys (PCP_ALTERNATE_KEY_STORAGE_LOCATION): %s", rc((u32)s).s);
    if (s) return false;
    t->alternate = true;
    return true;
}

/*
 * A key made and finalized; 0 where it could not be, said, and `*why` what Windows answered. `usage`: PCP_KEY_USAGE_POLICY,
 * `bits`: 0 for the curve's.
 */
static NCRYPT_KEY_HANDLE make_key(tpm_probe *t, const wchar_t *alg, const wchar_t *name, DWORD usage, DWORD bits, const char *what,
                                  SECURITY_STATUS *why)
{
    NCRYPT_KEY_HANDLE k = 0;
    LARGE_INTEGER t0 = clock_now();
    SECURITY_STATUS s = t->NCryptCreatePersistedKey(t->prov, &k, alg, name, 0, NCRYPT_OVERWRITE_KEY_FLAG);
    const char *step = "NCryptCreatePersistedKey";
    if (!s && bits) {
        s = t->NCryptSetProperty(k, NCRYPT_LENGTH_PROPERTY, (PBYTE)&bits, sizeof(bits), 0);
        step = "NCRYPT_LENGTH_PROPERTY";
    }
    if (!s && usage) {
        s = t->NCryptSetProperty(k, NCRYPT_PCP_KEY_USAGE_POLICY_PROPERTY, (PBYTE)&usage, sizeof(usage), 0);
        step = "PCP_KEY_USAGE_POLICY";
    }
    if (!s) {
        s = t->NCryptFinalizeKey(k, NCRYPT_SILENT_FLAG);
        step = "NCryptFinalizeKey";
    }
    *why = s;
    if (s) {
        say(t, "   %s: %s %s (%u ms)%s", what, step, rc((u32)s).s, ms_since(t, t0), t->alternate ? " in the app's data folder" : "");
        if (k) t->NCryptFreeObject(k);
        return 0;
    }
    t->made++;
    say(t, "   %s: made in the TPM (%u ms)%s", what, ms_since(t, t0), t->alternate ? ", kept in the app's data folder" : "");
    return k;
}

/* A key made, and where Windows' folder for it was closed to the app (a file's error, access denied), made in the app's. */
static NCRYPT_KEY_HANDLE make_key_anywhere(tpm_probe *t, const wchar_t *alg, const wchar_t *name, DWORD usage, DWORD bits, const char *what)
{
    SECURITY_STATUS why = 0;
    NCRYPT_KEY_HANDLE k = make_key(t, alg, name, usage, bits, what, &why);
    bool storage = why == (SECURITY_STATUS)0x80070005 || why == (SECURITY_STATUS)NTE_PERM || ((u32)why & 0xFFFF0000u) == 0x80070000u;
    if (!k && storage && use_alternate(t)) k = make_key(t, alg, name, usage, bits, what, &why);
    return k;
}

/* A SHA-256 digest signed with the key: whether it is a key the app can use. */
static void sign_with(tpm_probe *t, NCRYPT_KEY_HANDLE k, bool rsa, const char *what)
{
    u8 digest[32], sig[600];
    DWORD cb = 0;
    BCRYPT_PKCS1_PADDING_INFO pad;
    LARGE_INTEGER t0;
    SECURITY_STATUS s;
    BCryptGenRandom(NULL, digest, sizeof(digest), BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    pad.pszAlgId = BCRYPT_SHA256_ALGORITHM;
    t0 = clock_now();
    s = t->NCryptSignHash(k, rsa ? &pad : NULL, digest, sizeof(digest), sig, sizeof(sig), &cb, (rsa ? NCRYPT_PAD_PKCS1_FLAG : 0) | NCRYPT_SILENT_FLAG);
    say(t, "   %s: a SHA-256 digest signed, NCryptSignHash %s (%u ms), %u bytes", what, rc((u32)s).s, ms_since(t, t0), s ? 0u : (unsigned)cb);
}

static bool hash_parts(const wchar_t *alg, const u8 *key, ULONG key_size, const u8 *const *part, const ULONG *size, int n, u8 *out, ULONG out_size);

/* The name of the key whose TPM2B_PUBLIC starts `pub` (its name algorithm SHA-256 alone): false where it is not one. */
static bool public_name(const u8 *pub, DWORD avail, u8 out[34])
{
    const u8 *part[1];
    ULONG size[1];
    u16 n = avail >= 6 ? be16(pub) : 0;
    if (n < 4 || (DWORD)n + 2 > avail || be16(pub + 4) != 0x000B) return false;
    part[0] = pub + 2, size[0] = n;
    put16(out, 0x000B);
    return hash_parts(BCRYPT_SHA256_ALGORITHM, NULL, 0, part, size, 1, out + 2, 32);
}

/*
 * A key's qualified name under the storage root key at 0x81000001, where the provider makes its keys: SHA-256 of the
 * root's qualified name (TPM2_ReadPublic through TBS, read once) and the key's name. False where TBS would not tell.
 */
static bool qualified_name(tpm_probe *t, const u8 name[34], u8 out[34])
{
    const u8 *part[2];
    ULONG size[2];
    if (!t->srk_tried) {
        struct { UINT32 version, flags; } params = { 2, 4 /* includeTpm20 */ };
        static const u8 cmd[14] = { 0x80, 0x01, 0, 0, 0, 14, 0, 0, 0x01, 0x73, 0x81, 0, 0, 0x01 };
        u8 resp[2048];
        UINT32 n = sizeof(resp);
        void *ctx = NULL;
        t->srk_tried = true;
        if (t->Tbsi_Context_Create && t->Tbsip_Submit_Command && t->Tbsip_Context_Close && !t->Tbsi_Context_Create(&params, &ctx)) {
            if (!t->Tbsip_Submit_Command(ctx, 0, 200, cmd, sizeof(cmd), resp, &n) && n >= 16 && !be32(resp + 6)) {
                u32 pub = be16(resp + 10), name_at = 12 + pub, qn_at;
                if (name_at + 2 <= n) {
                    qn_at = name_at + 2 + be16(resp + name_at);
                    if (qn_at + 2 <= n && be16(resp + qn_at) <= sizeof(t->srk_qn) && qn_at + 2 + be16(resp + qn_at) <= n) {
                        t->srk_qn_size = be16(resp + qn_at);
                        memcpy(t->srk_qn, resp + qn_at + 2, t->srk_qn_size);
                    }
                }
            }
            t->Tbsip_Context_Close(ctx);
        }
    }
    if (!t->srk_qn_size) return false;
    part[0] = t->srk_qn, size[0] = t->srk_qn_size;
    part[1] = name, size[1] = 34;
    put16(out, 0x000B);
    return hash_parts(BCRYPT_SHA256_ALGORITHM, NULL, 0, part, size, 2, out + 2, 32);
}

/*
 * Who signed a TPM statement (a TPMS_ATTEST: its qualifiedSigner) of a claim: the AIK given (`our_aik`), the key in the
 * claim's binding (said as `binding_key`), or one this probe cannot name.
 */
static const char *signer_of(tpm_probe *t, const u8 *statement, u32 statement_size, const u8 *binding, u32 binding_size, bool our_aik,
                             const char *binding_key)
{
    u8 name[34], qn[34];
    if (statement_size < 8 + 34 || be32(statement) != 0xFF544347u) return "a statement this probe cannot read";
    if (be16(statement + 6) != 34) return "a key this probe cannot name";
    if (our_aik && t->aik_named && qualified_name(t, t->aik_name, qn) && !memcmp(qn, statement + 8, 34)) return "the AIK given";
    if (public_name(binding, binding_size, name) && qualified_name(t, name, qn) && !memcmp(qn, statement + 8, 34)) return binding_key;
    if (!t->srk_qn_size) return "a key not named here (TBS did not give the storage root key)";
    return "a key not named here";
}

/*
 * The claim's binding as PCP gives an AIK's (TPM2B_PUBLIC, TPM2B_CREATION_DATA, TPM2B_ATTEST, TPMT_SIGNATURE): who signed
 * its creation statement, or NULL where it is not one.
 */
static const char *binding_signer(tpm_probe *t, const u8 *binding, u32 size, bool our_aik)
{
    u32 at = 0, k;
    for (k = 0; k < 2; k++) {
        if (at + 2 > size) return NULL;
        at += 2 + be16(binding + at);
    }
    if (at + 2 > size || at + 2 + be16(binding + at) > size) return NULL;
    return signer_of(t, binding + at + 2, be16(binding + at), binding, size, our_aik, "the binding's key itself");
}

/* The key's attestation by an AIK: NCryptCreateClaim's blob, its kind and size. */
static void claim(tpm_probe *t, NCRYPT_KEY_HANDLE k, NCRYPT_KEY_HANDLE aik, bool our_aik, const char *what)
{
    u8 nonce[32], *blob = NULL;
    NCryptBuffer buffer;
    NCryptBufferDesc params;
    DWORD size = 0;
    LARGE_INTEGER t0 = clock_now();
    SECURITY_STATUS s;
    bool with_nonce = true;
    if (!t->NCryptCreateClaim) {
        say(t, "   %s: ncrypt.dll has no NCryptCreateClaim", what);
        return;
    }
    BCryptGenRandom(NULL, nonce, sizeof(nonce), BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    buffer.cbBuffer = sizeof(nonce);
    buffer.BufferType = NCRYPTBUFFER_CLAIM_KEYATTESTATION_NONCE;
    buffer.pvBuffer = nonce;
    params.ulVersion = NCRYPTBUFFER_VERSION;
    params.cBuffers = 1;
    params.pBuffers = &buffer;
    s = t->NCryptCreateClaim(k, aik, NCRYPT_CLAIM_AUTHORITY_AND_SUBJECT, &params, NULL, 0, &size, 0);
    /* (A provider that takes no nonce says the parameter is wrong: asked again without one. Not for other refusals.) */
    if (s == (SECURITY_STATUS)NTE_INVALID_PARAMETER || s == (SECURITY_STATUS)NTE_NOT_SUPPORTED || s == (SECURITY_STATUS)0x80290403) {
        say(t, "   %s: NCryptCreateClaim(AUTHORITY_AND_SUBJECT) with a nonce %s (%u ms); again without one", what, rc((u32)s).s, ms_since(t, t0));
        with_nonce = false;
        t0 = clock_now();
        s = t->NCryptCreateClaim(k, aik, NCRYPT_CLAIM_AUTHORITY_AND_SUBJECT, NULL, NULL, 0, &size, 0);
    }
    if (!s && size) {
        blob = (u8 *)malloc(size);
        s = blob ? t->NCryptCreateClaim(k, aik, NCRYPT_CLAIM_AUTHORITY_AND_SUBJECT, with_nonce ? &params : NULL, blob, size, &size, 0) : (SECURITY_STATUS)0x8007000E;
    }
    if (s || !blob) {
        say(t, "   %s: NCryptCreateClaim(AUTHORITY_AND_SUBJECT) %s (%u ms)", what, rc((u32)s).s, ms_since(t, t0));
    } else if (size >= 28 && *(u32 *)blob == KEY_ATTESTATION_STATEMENT_MAGIC) {
        const u32 *h = (const u32 *)blob;
        u32 at = h[3] + h[4];
        char inner[160];
        const char *signer = NULL, *binder = NULL;
        inner[0] = 0;
        if (h[3] >= 28 && h[3] <= size && h[4] <= size - h[3] && h[5] <= size - h[3] - h[4] && at + 24 <= size &&
            *(const u32 *)(blob + at) == PCP_KEY_ATTESTATION_MAGIC) {
            const u32 *k = (const u32 *)(blob + at);
            snprintf(inner, sizeof(inner), " ('KADS': the TPM's statement %u bytes, its signature %u, the key's blob %u)", (unsigned)k[3],
                     (unsigned)k[4], (unsigned)k[5]);
            if (k[2] <= h[5] && k[3] <= h[5] - k[2]) {
                signer = signer_of(t, blob + at + k[2], k[3], blob + h[3], h[4], our_aik,
                                   our_aik ? "the key in the claim's binding, not the AIK given" : "the key in the claim's binding");
                binder = binding_signer(t, blob + h[3], h[4], our_aik);
            }
        }
        say(t, "   %s: ATTESTED, NCryptCreateClaim(AUTHORITY_AND_SUBJECT%s) %s (%u ms): %u bytes, a key attestation statement 'KAST' "
               "version %u for TPM %s -- a binding %u bytes, the key's attestation %u bytes%s, an opaque blob %u bytes",
            what, with_nonce ? ", a nonce" : "", rc((u32)s).s, ms_since(t, t0), (unsigned)size, (unsigned)h[1],
            h[2] == 2 ? "2.0" : h[2] == 1 ? "1.2" : "?", (unsigned)h[4], (unsigned)h[5], inner, (unsigned)h[6]);
        if (signer)
            say(t, "   %s: the TPM's statement (TPM2_Certify of the key) is signed by %s; the binding's creation statement by %s", what, signer,
                binder ? binder : "nothing this probe can read");
    } else if (size >= 24 && *(u32 *)blob == PCP_KEY_ATTESTATION_MAGIC) {
        const u32 *h = (const u32 *)blob;
        say(t, "   %s: ATTESTED, NCryptCreateClaim(AUTHORITY_AND_SUBJECT%s) %s (%u ms): %u bytes, PCP's key attestation 'KADS' for TPM %s -- "
               "the TPM's statement %u bytes, its signature %u bytes, the key's blob %u bytes",
            what, with_nonce ? ", a nonce" : "", rc((u32)s).s, ms_since(t, t0), (unsigned)size, h[1] == 2 ? "2.0" : h[1] == 1 ? "1.2" : "?",
            (unsigned)h[3], (unsigned)h[4], (unsigned)h[5]);
    } else {
        char magic[8];
        int i;
        for (i = 0; i < 4 && (size_t)i < size; i++) magic[i] = blob[i] >= 0x20 && blob[i] < 0x7F ? (char)blob[i] : '.';
        magic[i] = 0;
        say(t, "   %s: NCryptCreateClaim(AUTHORITY_AND_SUBJECT) %s (%u ms): %u bytes of an unknown kind, starting \"%s\"", what, rc((u32)s).s,
            ms_since(t, t0), (unsigned)size, magic);
    }
    free(blob);
}

/* ---------------------------------------------------------------- 3. the AIK's activation */

/* HMAC or plain hash over parts, by BCrypt (SHA-256 or SHA-1). */
static bool hash_parts(const wchar_t *alg, const u8 *key, ULONG key_size, const u8 *const *part, const ULONG *size, int n, u8 *out, ULONG out_size)
{
    BCRYPT_ALG_HANDLE a = NULL;
    BCRYPT_HASH_HANDLE h = NULL;
    bool ok = false;
    int i;
    if (BCryptOpenAlgorithmProvider(&a, alg, NULL, key ? BCRYPT_ALG_HANDLE_HMAC_FLAG : 0) != 0) return false;
    if (BCryptCreateHash(a, &h, NULL, 0, (PUCHAR)key, key ? key_size : 0, 0) == 0) {
        ok = true;
        for (i = 0; i < n && ok; i++)
            if (size[i] && BCryptHashData(h, (PUCHAR)part[i], size[i], 0) != 0) ok = false;
        if (ok && BCryptFinishHash(h, out, out_size, 0) != 0) ok = false;
        BCryptDestroyHash(h);
    }
    BCryptCloseAlgorithmProvider(a, 0);
    return ok;
}

/* TPM 2.0's KDFa with HMAC-SHA256 (Part 1, 11.4.10.2): HMAC(key, [i] || label || 0 || u || v || [bits]) to `bits`. */
static bool kdfa(const u8 *key, ULONG key_size, const char *label, const u8 *u, ULONG u_size, const u8 *v, ULONG v_size, u32 bits, u8 *out)
{
    u32 bytes = (bits + 7) / 8, done = 0, i = 1;
    while (done < bytes) {
        u8 counter[4], length[4], block[32];
        const u8 *part[5];
        ULONG size[5];
        u32 take;
        put32(counter, i++);
        put32(length, bits);
        part[0] = counter, size[0] = 4;
        part[1] = (const u8 *)label, size[1] = (ULONG)strlen(label) + 1;
        part[2] = u, size[2] = u ? u_size : 0;
        part[3] = v, size[3] = v ? v_size : 0;
        part[4] = length, size[4] = 4;
        if (!hash_parts(BCRYPT_SHA256_ALGORITHM, key, key_size, part, size, 5, block, sizeof(block))) return false;
        take = bytes - done < 32 ? bytes - done : 32;
        memcpy(out + done, block, take);
        done += take;
    }
    return true;
}

/* AES-128 in CFB with a 128-bit feedback and a zero IV, as TPM 2.0 encrypts a credential (BCrypt's CFB is 8-bit unless told). */
static bool aes_cfb(const u8 key[16], const u8 *in, ULONG n, u8 *out)
{
    BCRYPT_ALG_HANDLE a = NULL;
    BCRYPT_KEY_HANDLE k = NULL;
    u8 feedback[16], stream[16];
    ULONG off, got, j;
    bool ok = false;
    memset(feedback, 0, sizeof(feedback));
    if (BCryptOpenAlgorithmProvider(&a, BCRYPT_AES_ALGORITHM, NULL, 0) != 0) return false;
    if (BCryptSetProperty(a, BCRYPT_CHAINING_MODE, (PUCHAR)BCRYPT_CHAIN_MODE_ECB, (ULONG)sizeof(BCRYPT_CHAIN_MODE_ECB), 0) == 0 &&
        BCryptGenerateSymmetricKey(a, &k, NULL, 0, (PUCHAR)key, 16, 0) == 0) {
        ok = true;
        for (off = 0; off < n && ok; off += 16) {
            ULONG m = n - off < 16 ? n - off : 16;
            if (BCryptEncrypt(k, feedback, 16, NULL, NULL, 0, stream, 16, &got, 0) != 0) ok = false;
            for (j = 0; j < m && ok; j++) out[off + j] = in[off + j] ^ stream[j];
            if (ok && m == 16) memcpy(feedback, out + off, 16);
        }
        BCryptDestroyKey(k);
    }
    BCryptCloseAlgorithmProvider(a, 0);
    return ok;
}

/*
 * The seed of a credential, and that seed as only the endorsement key can recover it (TPM 2.0 Part 1, 24.4 and annexes
 * B.10 and C.6.4): with the RSA key, the seed random and OAEP-encrypted (SHA-256, the label "IDENTITY" with its zero), in a
 * TPM2B_ENCRYPTED_SECRET; with the P-256 key, an ephemeral key's point, the seed KDFe of the two keys' shared secret, the
 * point as a TPMS_ECC_POINT in a TPM2B_ENCRYPTED_SECRET. False where BCrypt could not.
 */
static bool credential_seed(const tpm_probe *t, bool ecc, u8 seed[32], u8 *secret, DWORD *secret_size, DWORD room)
{
    BCRYPT_ALG_HANDLE a = NULL;
    BCRYPT_KEY_HANDLE ek = NULL, eph = NULL;
    BCRYPT_SECRET_HANDLE agreed = NULL;
    bool ok = false;
    if (!ecc) {
        BCRYPT_OAEP_PADDING_INFO oaep;
        ULONG enc_size = 0;
        if (room < 2 || BCryptGenRandom(NULL, seed, 32, BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) return false;
        if (BCryptOpenAlgorithmProvider(&a, BCRYPT_RSA_ALGORITHM, NULL, 0) != 0) return false;
        if (BCryptImportKeyPair(a, NULL, BCRYPT_RSAPUBLIC_BLOB, &ek, (PUCHAR)t->ekpub, t->ekpub_size, 0) == 0) {
            oaep.pszAlgId = BCRYPT_SHA256_ALGORITHM;
            oaep.pbLabel = (PUCHAR) "IDENTITY"; /* with its terminating zero, 9 bytes */
            oaep.cbLabel = 9;
            ok = BCryptEncrypt(ek, seed, 32, &oaep, NULL, 0, secret + 2, room - 2, &enc_size, BCRYPT_PAD_OAEP) == 0;
            BCryptDestroyKey(ek);
        }
        BCryptCloseAlgorithmProvider(a, 0);
        if (!ok) return false;
        put16(secret, enc_size);
        *secret_size = 2 + enc_size;
        return true;
    }
    if (room < 2 + 68) return false;
    if (BCryptOpenAlgorithmProvider(&a, BCRYPT_ECDH_P256_ALGORITHM, NULL, 0) != 0) return false;
    {
        u8 pub[sizeof(BCRYPT_ECCKEY_BLOB) + 64], mine[sizeof(BCRYPT_ECCKEY_BLOB) + 64], z[32], zb[32];
        BCRYPT_ECCKEY_BLOB *head = (BCRYPT_ECCKEY_BLOB *)pub;
        ULONG got = 0, i;
        head->dwMagic = BCRYPT_ECDH_PUBLIC_P256_MAGIC;
        head->cbKey = 32;
        memcpy(pub + sizeof(*head), t->ecc_x, 32);
        memcpy(pub + sizeof(*head) + 32, t->ecc_y, 32);
        if (BCryptImportKeyPair(a, NULL, BCRYPT_ECCPUBLIC_BLOB, &ek, pub, sizeof(pub), 0) == 0 && BCryptGenerateKeyPair(a, &eph, 256, 0) == 0 &&
            BCryptFinalizeKeyPair(eph, 0) == 0 && BCryptExportKey(eph, NULL, BCRYPT_ECCPUBLIC_BLOB, mine, sizeof(mine), &got, 0) == 0 &&
            got == sizeof(mine) && BCryptSecretAgreement(eph, ek, &agreed, 0) == 0 &&
            BCryptDeriveKey(agreed, BCRYPT_KDF_RAW_SECRET, NULL, z, sizeof(z), &got, 0) == 0 && got == 32) {
            /* (BCrypt gives the shared x least significant byte first; the TPM's Z is big-endian.) */
            u8 counter[4];
            const u8 *part[5];
            ULONG size[5];
            for (i = 0; i < 32; i++) zb[i] = z[31 - i];
            /* KDFe: SHA-256(1 || Z || "IDENTITY" and its zero || the ephemeral point's x || the endorsement key's x). */
            put32(counter, 1);
            part[0] = counter, size[0] = 4;
            part[1] = zb, size[1] = 32;
            part[2] = (const u8 *)"IDENTITY", size[2] = 9;
            part[3] = mine + sizeof(*head), size[3] = 32;
            part[4] = t->ecc_x, size[4] = 32;
            ok = hash_parts(BCRYPT_SHA256_ALGORITHM, NULL, 0, part, size, 5, seed, 32);
            put16(secret, 68);
            put16(secret + 2, 32);
            memcpy(secret + 4, mine + sizeof(*head), 32);
            put16(secret + 36, 32);
            memcpy(secret + 38, mine + sizeof(*head) + 32, 32);
            *secret_size = 2 + 68;
            SecureZeroMemory(z, sizeof(z));
            SecureZeroMemory(zb, sizeof(zb));
        }
    }
    if (agreed) BCryptDestroySecret(agreed);
    if (eph) BCryptDestroyKey(eph);
    if (ek) BCryptDestroyKey(ek);
    BCryptCloseAlgorithmProvider(a, 0);
    return ok;
}

/*
 * TPM2_MakeCredential's steps for the AIK whose name is `name`, with one of the endorsement keys (the TCG's default
 * templates: RSA 2048 or P-256, SHA-256, AES-128 CFB): what PCP's PCP_TPM12_IDACTIVATION takes on a TPM 2.0,
 * TPM2B_ID_OBJECT then TPM2B_ENCRYPTED_SECRET (as go-attestation gives it). Its size, or 0.
 */
static DWORD make_credential(const tpm_probe *t, bool ecc, const u8 *name, ULONG name_size, const u8 *secret, ULONG secret_size, u8 *out,
                             DWORD out_size)
{
    u8 seed[32], enc_seed[600], sym[16], plain[2 + 64], enc_id[2 + 64], hmac_key[32], hmac[32];
    DWORD enc_size = 0, total;
    ULONG plain_size = 2 + secret_size;
    const u8 *part[2];
    ULONG size[2];
    bool ok;
    if (secret_size > 64 || !credential_seed(t, ecc, seed, enc_seed, &enc_size, sizeof(enc_seed))) return 0;
    put16(plain, secret_size);
    memcpy(plain + 2, secret, secret_size);
    ok = kdfa(seed, sizeof(seed), "STORAGE", name, name_size, NULL, 0, 128, sym) && aes_cfb(sym, plain, plain_size, enc_id) &&
         kdfa(seed, sizeof(seed), "INTEGRITY", NULL, 0, NULL, 0, 256, hmac_key);
    SecureZeroMemory(seed, sizeof(seed));
    if (!ok) return 0;
    part[0] = enc_id, size[0] = plain_size;
    part[1] = name, size[1] = name_size;
    if (!hash_parts(BCRYPT_SHA256_ALGORITHM, hmac_key, sizeof(hmac_key), part, size, 2, hmac, sizeof(hmac))) return 0;
    total = 2 + (2 + 32 + plain_size) + enc_size;
    if (total > out_size) return 0;
    put16(out, 2 + 32 + plain_size);
    put16(out + 2, 32);
    memcpy(out + 4, hmac, 32);
    memcpy(out + 36, enc_id, plain_size);
    memcpy(out + 36 + plain_size, enc_seed, enc_size);
    return total;
}

/* A credential for the AIK made with one endorsement key and given to the TPM to open: true when the secret came back. */
static bool activate_with(tpm_probe *t, NCRYPT_KEY_HANDLE aik, bool ecc, const u8 *name, ULONG name_size)
{
    u8 secret[32], blob[1024], back[64];
    DWORD cb = 0, blob_size;
    LARGE_INTEGER t0;
    SECURITY_STATUS s;
    const char *which = ecc ? "the ECC endorsement key" : "the RSA endorsement key";
    BCryptGenRandom(NULL, secret, sizeof(secret), BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    blob_size = make_credential(t, ecc, name, name_size, secret, sizeof(secret), blob, sizeof(blob));
    if (!blob_size) {
        say(t, "   activation with %s: the credential could not be made here (BCrypt)", which);
        return false;
    }
    t0 = clock_now();
    s = t->NCryptSetProperty(aik, NCRYPT_PCP_TPM12_IDACTIVATION_PROPERTY, blob, blob_size, 0);
    if (!s) s = t->NCryptGetProperty(aik, NCRYPT_PCP_TPM12_IDACTIVATION_PROPERTY, back, sizeof(back), &cb, 0);
    if (s) {
        say(t, "   activation with %s: PCP_TPM12_IDACTIVATION %s (%u ms)%s", which, rc((u32)s).s, ms_since(t, t0),
            s == (SECURITY_STATUS)0x80280084 ? " -- the TPM did not open it with that key" : "");
        return false;
    }
    if (cb == sizeof(secret) && !memcmp(back, secret, sizeof(secret))) {
        say(t, "   activation with %s: ACTIVATED (%u ms) -- a credential made here with its public half was opened by the TPM: "
               "the AIK and that endorsement key are one TPM's",
            which, ms_since(t, t0));
        return true;
    }
    say(t, "   activation with %s: the TPM gave back %u bytes, not the secret (%u ms)", which, (unsigned)cb, ms_since(t, t0));
    return false;
}

/*
 * The AIK's identity binding (TPM2B_PUBLIC, TPM2B_CREATION_DATA, TPM2B_ATTEST, TPMT_SIGNATURE on a TPM 2.0), its name
 * worked out from the public area, and a credential for that name activated by the TPM: made with the RSA endorsement key,
 * and where the TPM does not open that one, with the ECC key (Windows may activate with either: go-attestation's issue 479).
 */
static void step_activation(tpm_probe *t, NCRYPT_KEY_HANDLE aik)
{
    u8 binding[2048];
    DWORD cb = 0;
    LARGE_INTEGER t0 = clock_now();
    SECURITY_STATUS s = t->NCryptGetProperty(aik, NCRYPT_PCP_TPM12_IDBINDING_PROPERTY, binding, sizeof(binding), &cb, 0);
    say(t, "   the AIK's identity binding (PCP_TPM12_IDBINDING) %s (%u ms), %u bytes", rc((u32)s).s, ms_since(t, t0), s ? 0u : (unsigned)cb);
    if (s) return;
    if (!public_name(binding, cb, t->aik_name)) {
        say(t, "   activation: not tried, the binding does not start with a public area of a SHA-256 name");
        return;
    }
    t->aik_named = true;
    if (!t->ekpub_size && !t->ecc_ek) {
        say(t, "   activation: not tried, no endorsement key's public half was readable");
        return;
    }
    if (t->ekpub_size && activate_with(t, aik, false, t->aik_name, sizeof(t->aik_name))) return;
    if (t->ecc_ek) activate_with(t, aik, true, t->aik_name, sizeof(t->aik_name));
}

/* ---------------------------------------------------------------- 5. Windows' own AIK */

static void step_windows_aik(tpm_probe *t, NCRYPT_KEY_HANDLE key)
{
    NCRYPT_KEY_HANDLE wa = 0;
    LARGE_INTEGER t0 = clock_now();
    SECURITY_STATUS s = t->NCryptOpenKey(t->prov, &wa, L"Windows AIK", 0, NCRYPT_MACHINE_KEY_FLAG | NCRYPT_SILENT_FLAG);
    say(t, "5. Windows' own AIK, the machine key \"Windows AIK\": NCryptOpenKey %s (%u ms)", rc((u32)s).s, ms_since(t, t0));
    if (s) return;
    if (have_crypt32(t)) {
        HCERTSTORE pool = t->CertOpenStore(CERT_STORE_PROV_MEMORY, 0, 0, 0, NULL), leaves = t->CertOpenStore(CERT_STORE_PROV_MEMORY, 0, 0, 0, NULL);
        if (pool && leaves) {
            PCCERT_CONTEXT c = NULL;
            property_certs(t, wa, NCRYPT_CERTIFICATE_PROPERTY, "Windows AIK's certificate", true, pool, leaves);
            while ((c = t->CertEnumCertificatesInStore(leaves, c)) != NULL) describe_chain(t, "Windows AIK's certificate", c, pool);
        }
        if (pool) t->CertCloseStore(pool, 0);
        if (leaves) t->CertCloseStore(leaves, 0);
    }
    if (key) claim(t, key, wa, false, "the RSA key by Windows' AIK");
    t->NCryptFreeObject(wa);
}

/* ---------------------------------------------------------------- 6. deleting */

static void remove_key(tpm_probe *t, NCRYPT_KEY_HANDLE *k, const wchar_t *name, const char *what)
{
    NCRYPT_KEY_HANDLE again = 0;
    SECURITY_STATUS s, found;
    if (!*k) return;
    s = t->NCryptDeleteKey(*k, 0);
    if (s) t->NCryptFreeObject(*k);
    *k = 0;
    found = t->NCryptOpenKey(t->prov, &again, name, 0, NCRYPT_SILENT_FLAG);
    if (!found) t->NCryptFreeObject(again);
    if (found == (SECURITY_STATUS)NTE_BAD_KEYSET) t->gone++;
    say(t, "   %s: NCryptDeleteKey %s; looked for again: %s", what, rc((u32)s).s,
        found == (SECURITY_STATUS)NTE_BAD_KEYSET ? "gone" : found ? rc((u32)found).s : "STILL THERE");
}

/* ---------------------------------------------------------------- the probe */

void mg_host_tpm_probe(const char *data_dir, void(MG_HOSTCB *line)(const char *text, void *user), void *user)
{
    tpm_probe *t = (tpm_probe *)calloc(1, sizeof(*t));
    NCRYPT_KEY_HANDLE aik = 0, rsa = 0, ecc = 0;
    LARGE_INTEGER start;
    if (!t) return;
    t->out = line;
    t->user = user;
    t->data_dir = data_dir;
    QueryPerformanceFrequency(&t->freq);
    start = clock_now();
    say(t, "whether the TPM makes and attests a key for the app, asking nobody and showing nothing; nothing is sent anywhere");
    load(t);
    step_tbs(t);
    if (!have_ncrypt(t)) {
        say(t, "2. ncrypt.dll %s: no key can be made", t->ncrypt ? "lacks a function the probe calls" : "did not load");
    } else if (step_provider(t)) {
        step_ek_certificates(t);
        step_leftovers(t);
        say(t, "3. an attestation identity key (AIK), RSA 2048");
        aik = make_key_anywhere(t, BCRYPT_RSA_ALGORITHM, KEY_AIK, NCRYPT_PCP_IDENTITY_KEY, 2048, "the AIK");
        if (aik) step_activation(t, aik);
        say(t, "4. a key of the app's, RSA 2048, then ECDSA P-256");
        rsa = make_key_anywhere(t, BCRYPT_RSA_ALGORITHM, KEY_RSA, NCRYPT_PCP_SIGNATURE_KEY, 2048, "the RSA key");
        if (rsa) {
            sign_with(t, rsa, true, "the RSA key");
            if (aik) claim(t, rsa, aik, true, "the RSA key by the AIK");
            else claim(t, rsa, 0, false, "the RSA key, no AIK given");
        }
        ecc = make_key_anywhere(t, BCRYPT_ECDSA_P256_ALGORITHM, KEY_ECC, NCRYPT_PCP_SIGNATURE_KEY, 0, "the P-256 key");
        if (ecc) {
            sign_with(t, ecc, false, "the P-256 key");
            if (aik) claim(t, ecc, aik, true, "the P-256 key by the AIK");
            else claim(t, ecc, 0, false, "the P-256 key, no AIK given");
        }
        step_windows_aik(t, rsa);
        say(t, "6. the keys deleted");
        remove_key(t, &rsa, KEY_RSA, "the RSA key");
        remove_key(t, &ecc, KEY_ECC, "the P-256 key");
        remove_key(t, &aik, KEY_AIK, "the AIK");
        if (t->alternate) RemoveDirectoryW(t->alt_dir);
        t->NCryptFreeObject(t->prov);
    }
    say(t, "done in %u ms: %u key%s made, %u deleted and gone%s", ms_since(t, start), t->made, t->made == 1 ? "" : "s", t->gone,
        t->made != t->gone ? " -- A KEY WAS LEFT BEHIND" : "");
    while (t->seen_count) free(t->seen[--t->seen_count]);
    if (t->ncrypt) FreeLibrary(t->ncrypt);
    if (t->tbs) FreeLibrary(t->tbs);
    if (t->crypt32) FreeLibrary(t->crypt32);
    free(t);
}

#else

#include "mg_host.h"

void mg_host_tpm_probe(const char *data_dir, void(MG_HOSTCB *line)(const char *text, void *user), void *user)
{
    (void)data_dir;
    line("tpm: this target does not include the TPM probe", user);
}

#endif
