#include <aml.h>
#include <mod/logger.h>
#include <ARMPatch/armpatch_src/ARMPatch.h>
#include <vtable_hooker.h>
#include <modslist.h>
#include <mls.h>
#include <unordered_map>
#include <mutex>
#include <atomic>
#include <memory>
#include <thread>
#include <deque>
#include <condition_variable>
#include <fcntl.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <unistd.h>
#include <dirent.h>
#include <sys/system_properties.h>

#include <stdio.h>
#include <time.h>
#include <jnifn.h>
#include <mod/localref.h>
#include <mod/scopeguard.h>

#include <Gloss.h>

#include <dex_bridge.h>
#include <httputils.h>
#include <cryptutils.h>

char g_szAMLFeatures[2048] = "AML ARMPATCH HOOK CONFIG INTERFACE GLOSS ";
extern char g_szAppName[256], g_szFakeAppName[256], g_szNativeLibPath[512];
extern char g_szCfgPath[256], g_szAndroidDataDir[256], g_szAndroidDataRootDir[256];
extern char g_szInternalStoragePath[256], g_szInternalModsDir[256];
extern char g_szUserAgent[256];
extern const char* g_szDataDir;
extern jobject appContext;
extern bool g_bEnableFileDownloads, g_bMLSOnlyManualSaves;
extern int g_nDownloadTimeout, g_nFailedToLoad;
extern thread_local int g_nLatestDownloadErrorCode;
extern pid_t g_MainThreadID;

extern JavaVM *g_pJavaVM;
extern jobject appContext;
JNIEnv* GetCurrentJNI();
jobject GetCurrentContext();
jobject GetCurrentActivity();
AAssetManager* GetCurrentAssetManager();
bool PushToJavaUIThread(void (*fn)(void*), void* data);
void CopyNewsString(char* buf, size_t len);

template<typename T>
static LocalRef<T> MakeJNILocalRef(JNIEnv* env, T ref)
{
    return LocalRef<T>(ref, [env](T localRef)
    {
        if(localRef) env->DeleteLocalRef(localRef);
    });
}

static jobject GetVisibleActivity(JNIEnv* env);

static char g_szAppVersionName[96] = "";
static char g_szApkPath[512] = "";
static char g_szApkMD5[MINIMUM_MD5_BUF_SIZE] = "";
static int64_t g_nAppVersionCode = -1;
static bool g_bAppPackageInfoInited = false;

static bool CopyJStringUTF(JNIEnv* env, jstring str, char* out, size_t outLen)
{
    if(!env || !str || !out || outLen == 0) return false;

    const char* tmp = env->GetStringUTFChars(str, NULL);
    if(!tmp)
    {
        if(env->ExceptionCheck()) env->ExceptionClear();
        return false;
    }
    snprintf(out, outLen, "%s", tmp);
    env->ReleaseStringUTFChars(str, tmp);
    return true;
}

static bool InitAppPackageInfo()
{
    if(g_bAppPackageInfoInited) return true;

    JNIEnv* env = GetCurrentJNI();
    jobject context = ::GetCurrentContext();
    if(!context) context = appContext;
    if(!env || !context) return false;

    auto contextCls = MakeJNILocalRef(env, env->GetObjectClass(context));
    if(!contextCls.Get())
    {
        if(env->ExceptionCheck()) env->ExceptionClear();
        return false;
    }

    jmethodID getPackageName = env->GetMethodID(contextCls.Get(), "getPackageName", "()Ljava/lang/String;");
    jmethodID getPackageManager = env->GetMethodID(contextCls.Get(), "getPackageManager", "()Landroid/content/pm/PackageManager;");
    jmethodID getApplicationInfo = env->GetMethodID(contextCls.Get(), "getApplicationInfo", "()Landroid/content/pm/ApplicationInfo;");
    if(!getPackageName || !getPackageManager || !getApplicationInfo)
    {
        if(env->ExceptionCheck()) env->ExceptionClear();
        return false;
    }

    auto packageName = MakeJNILocalRef(env, (jstring)env->CallObjectMethod(context, getPackageName));
    auto packageManager = MakeJNILocalRef(env, env->CallObjectMethod(context, getPackageManager));
    auto appInfo = MakeJNILocalRef(env, env->CallObjectMethod(context, getApplicationInfo));
    if(env->ExceptionCheck()) env->ExceptionClear();

    if(appInfo.Get())
    {
        auto appInfoCls = MakeJNILocalRef(env, env->GetObjectClass(appInfo.Get()));
        jfieldID sourceDirField = appInfoCls.Get() ? env->GetFieldID(appInfoCls.Get(), "sourceDir", "Ljava/lang/String;") : NULL;
        if(sourceDirField)
        {
            auto sourceDir = MakeJNILocalRef(env, (jstring)env->GetObjectField(appInfo.Get(), sourceDirField));
            CopyJStringUTF(env, sourceDir.Get(), g_szApkPath, sizeof(g_szApkPath));
        }
        else if(env->ExceptionCheck()) env->ExceptionClear();
    }

    if(packageManager.Get() && packageName.Get())
    {
        auto pmCls = MakeJNILocalRef(env, env->GetObjectClass(packageManager.Get()));
        jmethodID getPackageInfo = pmCls.Get() ? env->GetMethodID(pmCls.Get(), "getPackageInfo", "(Ljava/lang/String;I)Landroid/content/pm/PackageInfo;") : NULL;
        if(getPackageInfo)
        {
            auto packageInfo = MakeJNILocalRef(env, env->CallObjectMethod(packageManager.Get(), getPackageInfo, packageName.Get(), 0));
            if(env->ExceptionCheck()) env->ExceptionClear();
            if(packageInfo.Get())
            {
                auto piCls = MakeJNILocalRef(env, env->GetObjectClass(packageInfo.Get()));
                jfieldID versionNameField = piCls.Get() ? env->GetFieldID(piCls.Get(), "versionName", "Ljava/lang/String;") : NULL;
                if(versionNameField)
                {
                    auto versionName = MakeJNILocalRef(env, (jstring)env->GetObjectField(packageInfo.Get(), versionNameField));
                    CopyJStringUTF(env, versionName.Get(), g_szAppVersionName, sizeof(g_szAppVersionName));
                }
                else if(env->ExceptionCheck()) env->ExceptionClear();

                jmethodID getLongVersionCode = piCls.Get() ? env->GetMethodID(piCls.Get(), "getLongVersionCode", "()J") : NULL;
                if(getLongVersionCode)
                {
                    g_nAppVersionCode = (int64_t)env->CallLongMethod(packageInfo.Get(), getLongVersionCode);
                }
                else
                {
                    if(env->ExceptionCheck()) env->ExceptionClear();
                    jfieldID versionCodeField = piCls.Get() ? env->GetFieldID(piCls.Get(), "versionCode", "I") : NULL;
                    if(versionCodeField) g_nAppVersionCode = env->GetIntField(packageInfo.Get(), versionCodeField);
                    else if(env->ExceptionCheck()) env->ExceptionClear();
                }
            }
        }
        else if(env->ExceptionCheck()) env->ExceptionClear();
    }

    g_bAppPackageInfoInited = (g_szAppVersionName[0] != 0 || g_szApkPath[0] != 0 || g_nAppVersionCode >= 0);
    return g_bAppPackageInfoInited;
}

inline bool HasFakeAppName()
{
    return (g_szFakeAppName[0] != 0 && strlen(g_szFakeAppName) > 5);
}

const char* AML::GetCurrentGame()
{
    return HasFakeAppName() ? g_szFakeAppName : g_szAppName;
}

const char* AML::GetConfigPath()
{
    return g_szCfgPath;
}

const char* AML::GetDataPath()
{
    return g_szDataDir;
}

const char* AML::GetAndroidDataPath()
{
    return g_szAndroidDataDir;
}

bool AML::HasMod(const char* szGUID)
{
    return modlist->HasMod(szGUID);
}

bool AML::HasModOfVersion(const char* szGUID, const char* szVersion)
{
    return modlist->HasModOfVersion(szGUID, szVersion);
}

uintptr_t AML::GetLib(const char* szLib)
{
    return ARMPatch::GetLib(szLib);
}

uintptr_t AML::GetSym(void* handle, const char* sym)
{
    return ARMPatch::GetSym(handle, sym);
}

uintptr_t AML::GetSym(uintptr_t libAddr, const char* sym)
{
    return ARMPatch::GetSym(libAddr, sym);
}

bool AML::Hook(void* handle, void* fnAddress, void** orgFnAddress)
{
    return ARMPatch::hookInternal(handle, fnAddress, orgFnAddress);
}

bool AML::HookPLT(void* handle, void* fnAddress, void** orgFnAddress)
{
    return ARMPatch::hookPLTInternal(handle, fnAddress, orgFnAddress);
}

int AML::Unprot(uintptr_t handle, size_t len)
{
    return ARMPatch::Unprotect(handle, len);
}

void AML::Write(uintptr_t dest, uintptr_t src, size_t size)
{
    ARMPatch::Write(dest, src, size);
}

void AML::Read(uintptr_t src, uintptr_t dest, size_t size)
{
    ARMPatch::Read(src, dest, size);
}

int AML::PlaceNOP(uintptr_t addr, size_t count)
{
    return ARMPatch::WriteNOP(addr, count);
}

int AML::PlaceJMP(uintptr_t addr, uintptr_t dest)
{
    return ARMPatch::WriteB(addr, dest);
}

int AML::PlaceRET(uintptr_t addr)
{
    return ARMPatch::WriteRET(addr);
}

uintptr_t AML::GetLibLength(const char* szLib)
{
    return ARMPatch::GetLibLength(szLib);
}

int AML::Redirect(uintptr_t addr, uintptr_t to)
{
    return ARMPatch::Redirect(addr, to);
}

void AML::PlaceBL(uintptr_t addr, uintptr_t dest)
{
    ARMPatch::WriteBL(addr, dest);
}

void AML::PlaceBLX(uintptr_t addr, uintptr_t dest)
{
#ifdef AML32
    ARMPatch::WriteBLX(addr, dest);
#else // AML64
    ARMPatch::WriteBL(addr, dest);
#endif
}

struct PatternByte
{
    size_t offset;
    uint8_t value;
};

static inline int HexNibble(unsigned char c)
{
    if(c >= '0' && c <= '9') return c - '0';
    if(c >= 'a' && c <= 'f') return c - 'a' + 10;
    if(c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static size_t ParsePattern(const char* pattern, std::vector<PatternByte>& fixed)
{
    fixed.clear();
    if(!pattern || !pattern[0]) return 0;

    size_t len = 0;
    const char* p = pattern;
    while(*p)
    {
        while(*p && isspace((unsigned char)*p)) ++p;
        if(!*p) break;

        const char* tok = p;
        while(*p && !isspace((unsigned char)*p)) ++p;
        size_t n = (size_t)(p - tok);

        if((n == 1 && tok[0] == '?') || (n == 2 && tok[0] == '?' && tok[1] == '?'))
        {
            ++len;
            continue;
        }

        int val = -1;
        if(n == 1) val = HexNibble((unsigned char)tok[0]);
        else if(n == 2)
        {
            int hi = HexNibble((unsigned char)tok[0]), lo = HexNibble((unsigned char)tok[1]);
            if(hi >= 0 && lo >= 0) val = (hi << 4) | lo;
        }
        if(val < 0)
        {
            logger->Error("Bad bytes pattern \"%.*s\" in \"%s\"!", (int)n, tok, pattern);
            fixed.clear();
            return 0;
        }
        fixed.push_back({ len++, (uint8_t)val });
    }

    // Prefer a non-00/non-FF byte as the memchr anchor
    for(size_t i = 0; i < fixed.size(); ++i)
    {
        if(fixed[i].value != 0x00 && fixed[i].value != 0xFF)
        {
            if(i != 0) std::swap(fixed[0], fixed[i]);
            break;
        }
    }
    return len;
}

static inline bool MatchPattern(const uint8_t* data, const std::vector<PatternByte>& fixed, size_t start = 0)
{
    for(size_t i = start; i < fixed.size(); ++i)
    {
        if(data[fixed[i].offset] != fixed[i].value) return false;
    }
    return true;
}

static const uint8_t* FindPatternNext(const uint8_t* cur, const uint8_t* end, const std::vector<PatternByte>& fixed)
{
    if(fixed.empty()) return (cur <= end) ? cur : NULL;

    const size_t anchorOff = fixed[0].offset;
    const uint8_t anchorVal = fixed[0].value;
    while(cur <= end)
    {
        const uint8_t* hit = (const uint8_t*)memchr(cur + anchorOff, anchorVal, (size_t)(end - cur) + 1);
        if(!hit) return NULL;
        const uint8_t* cand = hit - anchorOff;
        if(MatchPattern(cand, fixed, 1)) return cand;
        cur = cand + 1;
    }
    return NULL;
}

uintptr_t AML::PatternScan(const char* pattern, const char* soLib)
{
    uintptr_t libStart = GetLib(soLib);
    if(!libStart) return 0;
    return PatternScan(pattern, libStart, GetLibLength(soLib));
}

uintptr_t AML::PatternScan(const char* pattern, uintptr_t libStart, uintptr_t scanLen)
{
    std::vector<PatternByte> fixed;
    size_t patLen = ParsePattern(pattern, fixed);
    if(!libStart || !patLen || scanLen < patLen) return 0;

    const uint8_t* start = (const uint8_t*)libStart;
    return (uintptr_t)FindPatternNext(start, start + (scanLen - patLen), fixed);
}

void AML::PatchForThumb(bool forThumb)
{
    ARMPatch::bThumbMode = forThumb;
}

const char* AML::GetFeatures()
{
    return g_szAMLFeatures;
}

void AML::AddFeature(const char* f)
{
    strncat(g_szAMLFeatures, f, sizeof(g_szAMLFeatures) - strlen(g_szAMLFeatures) - 1);
    strncat(g_szAMLFeatures, " ", sizeof(g_szAMLFeatures) - strlen(g_szAMLFeatures) - 1);
}

void AML::HookVtableFunc(void* ptr, unsigned int funcNum, void* func, void** original, bool instantiate)
{
    ::HookVtableFunc(ptr, funcNum, func, original, instantiate);
}

bool AML::IsGameFaked()
{
    return HasFakeAppName();
}

const char* AML::GetRealCurrentGame()
{
    return g_szAppName;
}

void* AML::GetLibHandle(const char* soLib)
{
    return ARMPatch::GetLibHandle(soLib);
}

void* AML::GetLibHandle(uintptr_t addr)
{
    return ARMPatch::GetLibHandle(addr);
}

bool AML::IsCorrectXDLHandle(void* ptr)
{
    return ARMPatch::IsCorrectXDLHandle(ptr);
}

uintptr_t AML::GetLibXDL(void* ptr)
{
    return ARMPatch::GetLibXDL(ptr);
}

uintptr_t AML::GetAddrBaseXDL(uintptr_t addr)
{
    return ARMPatch::GetAddrBaseXDL(addr);
}

size_t AML::GetSymSizeXDL(void* ptr)
{
    return ARMPatch::GetSymSizeXDL(ptr);
}

const char* AML::GetSymNameXDL(void* ptr)
{
    return ARMPatch::GetSymNameXDL(ptr);
}

// Toasts need a Looper thread, so threads of mods and AML would fail
struct SToastTask { std::string text; bool longerDuration; };
static void ToastTask(void* data)
{
    SToastTask* task = (SToastTask*)data;
    ShowToastMessage(GetCurrentJNI(), appContext, task->text.c_str(), task->longerDuration ? 1 : 0);
    delete task;
}
void AML::ShowToast(bool longerDuration, const char* fmt, ...)
{
    if(!fmt) return;
    
    char txt[512];
    va_list args;
    va_start(args, fmt);
    vsnprintf(txt, sizeof(txt), fmt, args);
    va_end(args);

    SToastTask* task = new SToastTask { txt, longerDuration };
    if(!::PushToJavaUIThread(ToastTask, task)) ToastTask(task);
}

bool AML::DownloadFile(const char* url, const char* saveto)
{
    if(!g_bEnableFileDownloads) return false;
    return JHTTPUtils::DownloadFile(url, saveto, g_nDownloadTimeout, g_szUserAgent, true);
}

void AML::DownloadFile(const char* url, const char* saveto, DownloadCallback cb, void* data)
{
    if(!g_bEnableFileDownloads || !url || !url[0] || !saveto || !saveto[0])
    {
        g_nLatestDownloadErrorCode = 0;
        if(cb) cb(false, 0, data);
        return;
    }

    std::string urlCopy(url), saveCopy(saveto);
    std::thread([urlCopy = std::move(urlCopy), saveCopy = std::move(saveCopy), cb, data]()
    {
        bool ok = JHTTPUtils::DownloadFile(urlCopy.c_str(), saveCopy.c_str(), g_nDownloadTimeout, g_szUserAgent, true);
        if(cb) cb(ok, g_nLatestDownloadErrorCode, data);
    }).detach();
}

bool AML::DownloadFileToData(const char* url, char* out, size_t outLen)
{
    if(!g_bEnableFileDownloads) return false;
    return JHTTPUtils::DownloadFileToData(url, out, outLen, g_nDownloadTimeout, g_szUserAgent);
}

void AML::FileMD5(const char* path, char* out, size_t out_len)
{
    if(!out || out_len < MINIMUM_MD5_BUF_SIZE) return;

    out[0] = 0;
    if(!path || !path[0]) return;

    JMD5 md5;
    md5.Reset();
    if(md5.UpdateFile(path)) md5.Get(out, out_len);
}

int AML::GetModsLoadedCount()
{
    return modlist->GetModsNum();
}

JNIEnv* AML::GetJNIEnvironment()
{
    return GetCurrentJNI();
}

jobject AML::GetAppContextObject()
{
    return appContext;
}

bool AML::HasModOfBiggerVersion(const char* szGUID, const char* szVersion)
{
    return modlist->HasModOfBiggerVersion(szGUID, szVersion);
}

void AML::HookVtableFunc(void* ptr, unsigned int funcNum, unsigned int count, void* func, void** original, bool instantiate)
{
    ::HookVtableFunc(ptr, funcNum, count, func, original, instantiate);
}

int AML::PlaceNOP4(uintptr_t addr, size_t count)
{
    return ARMPatch::WriteNOP4(addr, count);
}

const char* AML::GetAndroidDataRootPath()
{
    return g_szAndroidDataRootDir;
}

bool AML::HookB(void* handle, void* fnAddress, void** orgFnAddress)
{
    return ARMPatch::hookBranchInternal(handle, fnAddress, orgFnAddress);
}

bool AML::HookBL(void* handle, void* fnAddress, void** orgFnAddress)
{
    return ARMPatch::hookBranchLinkInternal(handle, fnAddress, orgFnAddress);
}

bool AML::HookBLX(void* handle, void* fnAddress, void** orgFnAddress)
{
#ifdef AML32
    return ARMPatch::hookBranchLinkXInternal(handle, fnAddress, orgFnAddress);
#else // AML64
    return ARMPatch::hookBranchLinkInternal(handle, fnAddress, orgFnAddress);
#endif
}

void AML::MLSSaveFile()
{
    MLS::SaveFile();
}

bool AML::MLSHasValue(const char* key)
{
    return MLS::HasValue(key);
}

void AML::MLSDeleteValue(const char* key)
{
    MLS::DeleteValue(key);
}

void AML::MLSSetInt(const char* key, int32_t val)
{
    MLS::SetInt(key, val);
}

void AML::MLSSetFloat(const char* key, float val)
{
    MLS::SetFloat(key, val);
}

void AML::MLSSetInt64(const char* key, int64_t val)
{
    MLS::SetInt64(key, val);
}

void AML::MLSSetStr(const char* key, const char *val)
{
    MLS::SetStr(key, val);
}

bool AML::MLSGetInt(const char* key, int32_t *val)
{
    return MLS::GetInt(key, val);
}

bool AML::MLSGetFloat(const char* key, float *val)
{
    return MLS::GetFloat(key, val);
}

bool AML::MLSGetInt64(const char* key, int64_t *val)
{
    return MLS::GetInt64(key, val);
}

bool AML::MLSGetStr(const char* key, char *val, size_t len)
{
    return MLS::GetStr(key, val, len);
}

bool AML::IsThumbAddr(uintptr_t addr)
{
    return ARMPatch::IsThumbAddr(addr);
}

uintptr_t AML::GetBranchDest(uintptr_t addr)
{
    return ARMPatch::GetBranchDest(addr);
}

int AML::GetAndroidVersion()
{
    return g_nAndroidSDKVersion;
}

bool AML_CopyFile(const char* file, const char* dest);
bool AML::CopyFile(const char* file, const char* dest)
{
    return AML_CopyFile(file, dest);
}

void AML::RedirectReg(uintptr_t addr, uintptr_t to, bool doShortHook, GlossRegisters::e_reg targetReg)
{
#ifdef AML64
    if(doShortHook) Gloss::Inst::MakeArm64AbsoluteJump32(addr, to, (gloss_reg::e_reg)targetReg);
    else Gloss::Inst::MakeArm64AbsoluteJump(addr, to, (gloss_reg::e_reg)targetReg);
#endif
}

bool AML::HasAddrExecFlag(uintptr_t addr)
{
    return IsAddrExecute(addr);
}

void AML::ToggleHook(PHookHandle hook, bool enable)
{
    if(!hook) return;
    if(enable) GlossHookEnable(hook);
    else GlossHookDisable(hook);
}

void AML::DeHook(PHookHandle hook)
{
    if(!hook) return;
    GlossHookDelete(hook);
}

PHookHandle AML::HookInline(void* fnAddress, HookWithRegistersFn newFn, bool doShortHook)
{
#ifdef AML32
    uintptr_t addr = (uintptr_t)fnAddress;
    if(ARMPatch::IsThumbAddr(addr)) addr |= 0x1;
    return GlossHookInternal((void*)addr, (GlossHookInternalCallback)newFn, doShortHook, (addr & 0x1) ? i_set::$THUMB : i_set::$ARM);
#else // AML64
    return GlossHookInternal(fnAddress, (GlossHookInternalCallback)newFn, doShortHook, i_set::$ARM64);
#endif
}

bool bAML_HasFastmanModified = false;
bool AML::HasFastmanAPKModified()
{
    return bAML_HasFastmanModified;
}

const char* AML::GetInternalPath()
{
    return g_szInternalStoragePath;
}

const char* AML::GetInternalModsPath()
{
    return g_szInternalModsDir;
}

JavaVM* AML::GetJavaVM()
{
    return g_pJavaVM;
}

jobject AML::GetCurrentContext()
{
    return ::GetCurrentContext();
}

static jobject NewSystemServiceRef(const char* name)
{
    JNIEnv* env = GetCurrentJNI();
    jobject context = ::GetCurrentContext();
    if(!env || !context) return NULL;

    auto serviceName = MakeJNILocalRef(env, env->NewStringUTF(name));
    if(!serviceName.Get())
    {
        if(env->ExceptionCheck()) env->ExceptionClear();
        return NULL;
    }
    auto service = MakeJNILocalRef(env, CallJavaMethod<jobject>(context, "getSystemService", "(Ljava/lang/String;)Ljava/lang/Object;", serviceName.Get()));
    return service.Get() ? env->NewGlobalRef(service.Get()) : NULL;
}

static std::mutex g_VibroMutex;
static std::atomic<bool> g_bVibratorInited(false);
static jobject g_VibratorObject = NULL;
static jmethodID g_VibrateLongMethod = NULL, g_VibratePatternMethod = NULL, g_VibrateCancelMethod = NULL;

static bool InitVibroJNI(JNIEnv* env)
{
    if(g_bVibratorInited) return true;
    if(!env || !::GetCurrentContext()) return false;

    std::lock_guard<std::mutex> lock(g_VibroMutex);
    if(g_bVibratorInited) return true;

    auto vibratorCls = MakeJNILocalRef(env, env->FindClass("android/os/Vibrator"));
    if(!vibratorCls.Get())
    {
        if(env->ExceptionCheck()) env->ExceptionClear();
        return false;
    }

    jmethodID vibLong = env->GetMethodID(vibratorCls.Get(), "vibrate", "(J)V");
    jmethodID vibPattern = vibLong ? env->GetMethodID(vibratorCls.Get(), "vibrate", "([JI)V") : NULL;
    jmethodID vibCancel = vibPattern ? env->GetMethodID(vibratorCls.Get(), "cancel", "()V") : NULL;
    if(!vibCancel)
    {
        if(env->ExceptionCheck()) env->ExceptionClear();
        return false;
    }

    jobject vib = NewSystemServiceRef("vibrator");
    if(!vib) return false;

    g_VibratorObject = vib;
    g_VibrateLongMethod = vibLong;
    g_VibratePatternMethod = vibPattern;
    g_VibrateCancelMethod = vibCancel;
    g_bVibratorInited = true;
    return true;
}

void AML::DoVibro(int msTime)
{
    if(msTime < 1 || msTime > 3000) return; // do not vibrate THAT MUCH

    JNIEnv* env = GetCurrentJNI();
    if(env && InitVibroJNI(env))
    {
        env->CallVoidMethod(g_VibratorObject, g_VibrateLongMethod, (jlong)msTime);
        if(env->ExceptionCheck()) env->ExceptionClear();
    }
}

void AML::DoVibro(jlong* pattern, int patternItems)
{
    if(!pattern || patternItems <= 0) return;

    JNIEnv* env = GetCurrentJNI();
    if(env && InitVibroJNI(env))
    {
        auto patternArray = MakeJNILocalRef(env, env->NewLongArray(patternItems));
        if(!patternArray.Get())
        {
            if(env->ExceptionCheck()) env->ExceptionClear();
            return;
        }
        env->SetLongArrayRegion(patternArray.Get(), 0, patternItems, pattern);
        env->CallVoidMethod(g_VibratorObject, g_VibratePatternMethod, patternArray.Get(), -1);
        if(env->ExceptionCheck()) env->ExceptionClear();
    }
}

void AML::CancelVibro()
{
    JNIEnv* env = GetCurrentJNI();
    if(env && InitVibroJNI(env))
    {
        env->CallVoidMethod(g_VibratorObject, g_VibrateCancelMethod);
        if(env->ExceptionCheck()) env->ExceptionClear();
    }
}

float AML::GetBatteryLevel()
{
    static jobject batteryManager = NewSystemServiceRef("batterymanager");
    int level = batteryManager ? CallJavaMethod<jint>(batteryManager, "getIntProperty", "(I)I", (jint)4) : -1; // BATTERY_PROPERTY_CAPACITY
    return (level > 0 && level <= 100) ? (float)level : -1.0f;
}

const char* AML::GetNativeLibsPath()
{
    if(g_szNativeLibPath[0] == 0)
    {
        JNIEnv* env = GetCurrentJNI();
        if(!env) return "";

        auto jTmp = MakeJNILocalRef(env, GetNativeLibDir(env));
        if(!jTmp.Get()) return "";
        const char* szTmp = env->GetStringUTFChars(jTmp.Get(), NULL);
        if(!szTmp)
        {
            if(env->ExceptionCheck()) env->ExceptionClear();
            return "";
        }
        DEFER(env->ReleaseStringUTFChars(jTmp.Get(), szTmp));
        snprintf(g_szNativeLibPath, sizeof(g_szNativeLibPath), "%s", szTmp);
    }
    return g_szNativeLibPath;
}

bool AML::PushToJavaUIThread(void (*fn)(void*), void* data)
{
    return ::PushToJavaUIThread(fn, data);
}

AAssetManager* AML::GetAssetManager()
{
    return ::GetCurrentAssetManager();
}

void* AML::OpenAsset(const char* path, int mode)
{
    return AAssetManager_open(::GetCurrentAssetManager(), path, mode);
}

void AML::CloseAsset(void* asset)
{
    if(asset) AAsset_close((AAsset*)asset);
}

size_t AML::GetAssetSize(void* asset)
{
    if(!asset) return 0;
    return AAsset_getLength((AAsset*)asset);
}

const void* AML::GetAssetBuffer(void* asset)
{
    if(!asset) return NULL;
    return AAsset_getBuffer((AAsset*)asset);
}

void AML::ReadAsset(void* asset, void* buf, size_t count)
{
    if(!asset || !buf || count < 1) return;
    AAsset_read((AAsset*)asset, buf, count);
}

jobject AML::InjectSmaliDEX(const uint8_t* dexBytes, size_t dexSize, const char* classToInit)
{
    return ::InjectSmaliDEX(GetCurrentJNI(), dexBytes, dexSize, classToInit);
}

jobject AML::GetInjectedSmaliDEX(const char* className)
{
    auto it = g_InjectedInstances.find(className);
    if(it != g_InjectedInstances.end()) return it->second;
    return NULL;
}

static std::mutex g_DisplayMutex;
static std::atomic<bool> g_bDisplayMetricsReady(false);
static jmethodID g_GetResourcesMethod = NULL, g_GetDisplayMetricsMethod = NULL;
static jfieldID g_WidthPixelsField = NULL, g_HeightPixelsField = NULL, g_DensityDpiField = NULL;

static jobject GetDisplayMetrics(JNIEnv* env)
{
    jobject context = ::GetCurrentContext();
    if(!env || !context) return NULL;

    if(!g_bDisplayMetricsReady)
    {
        std::lock_guard<std::mutex> lock(g_DisplayMutex);
        if(!g_bDisplayMetricsReady)
        {
            auto ctxCls = MakeJNILocalRef(env, env->FindClass("android/content/Context"));
            auto resCls = MakeJNILocalRef(env, env->FindClass("android/content/res/Resources"));
            auto dmCls = MakeJNILocalRef(env, env->FindClass("android/util/DisplayMetrics"));
            if(ctxCls.Get() && resCls.Get() && dmCls.Get())
            {
                g_GetResourcesMethod = env->GetMethodID(ctxCls.Get(), "getResources", "()Landroid/content/res/Resources;");
                g_GetDisplayMetricsMethod = env->GetMethodID(resCls.Get(), "getDisplayMetrics", "()Landroid/util/DisplayMetrics;");
                g_WidthPixelsField = env->GetFieldID(dmCls.Get(), "widthPixels", "I");
                g_HeightPixelsField = env->GetFieldID(dmCls.Get(), "heightPixels", "I");
                g_DensityDpiField = env->GetFieldID(dmCls.Get(), "densityDpi", "I");
            }
            if(env->ExceptionCheck()) env->ExceptionClear();
            if(!g_GetResourcesMethod || !g_GetDisplayMetricsMethod || !g_WidthPixelsField || !g_HeightPixelsField || !g_DensityDpiField) return NULL;
            g_bDisplayMetricsReady = true;
        }
    }

    auto resources = MakeJNILocalRef(env, env->CallObjectMethod(context, g_GetResourcesMethod));
    if(env->ExceptionCheck() || !resources.Get())
    {
        env->ExceptionClear();
        return NULL;
    }
    jobject dm = env->CallObjectMethod(resources.Get(), g_GetDisplayMetricsMethod);
    if(env->ExceptionCheck())
    {
        env->ExceptionClear();
        return NULL;
    }
    return dm;
}

void AML::GetDisplaySize(int* width, int* height)
{
    if(!width && !height) return;

    JNIEnv* env = GetCurrentJNI();
    auto dm = MakeJNILocalRef(env, GetDisplayMetrics(env));
    if(!dm.Get()) return;

    if(width) *width = env->GetIntField(dm.Get(), g_WidthPixelsField);
    if(height) *height = env->GetIntField(dm.Get(), g_HeightPixelsField);
}

std::unordered_map<uintptr_t, size_t> g_PointerSizesMap;
uintptr_t AML::AllocateMemory(size_t size, bool executable)
{
    if(size == 0) return 0;

    int prot = PROT_READ | PROT_WRITE;
    if(executable) prot |= PROT_EXEC;

    void* allocatedAddr = mmap(NULL, size, prot, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
    if(allocatedAddr == MAP_FAILED) return 0;

    g_PointerSizesMap[(uintptr_t)allocatedAddr] = size;
    return (uintptr_t)allocatedAddr;
}

bool AML::FreeMemory(uintptr_t pointer)
{
    auto it = g_PointerSizesMap.find(pointer);
    if(it != g_PointerSizesMap.end())
    {
        if(munmap((void*)pointer, it->second) == 0)
        {
            g_PointerSizesMap.erase(it);
            return true;
        }
    }
    return false;
}

uintptr_t AML::ReadPointerChain(uintptr_t baseAddr, std::initializer_list<int> offsets)
{
    // Simplify walls of the code like that:
    //   int data = *(int*)( *(uintptr_t*)( *(uintptr_t*)player + 0x40 ) + 0x60 )
    //   Into this: int data = *(int*)aml->ReadPointerChain((uintptr_t)player, {0x40, 0x60})
    //       The returned value is an address; cast and dereference it yourself for the final value.
    uintptr_t currentAddr = baseAddr;
    for(int offset : offsets)
    {
        if(currentAddr == 0) return 0;
        currentAddr = *(uintptr_t*)currentAddr;
        currentAddr += offset;
    }
    return currentAddr;
}

std::vector<uintptr_t> AML::FindAllPatterns(const char* pattern, uintptr_t libStart, uintptr_t scanLen)
{
    std::vector<uintptr_t> foundAddresses;
    std::vector<PatternByte> fixed;
    size_t patLen = ParsePattern(pattern, fixed);
    if(!libStart || !patLen || scanLen < patLen) return foundAddresses;

    const uint8_t* cur = (const uint8_t*)libStart;
    const uint8_t* end = cur + (scanLen - patLen);
    while(const uint8_t* hit = FindPatternNext(cur, end, fixed))
    {
        foundAddresses.push_back((uintptr_t)hit);
        cur = hit + 1;
    }
    return foundAddresses;
}

bool AML::ComparePattern(uintptr_t addr, const char* pattern)
{
    if(!addr) return false;
    std::vector<PatternByte> fixed;
    if(!ParsePattern(pattern, fixed)) return false;
    return MatchPattern((const uint8_t*)addr, fixed);
}

void AML::ShowDialog(const char* title, const char* message, const char* buttonText, int styleResource)
{
    DialogStyle style; style.baseTheme = styleResource;
    ShowDialog(&style, title, message, buttonText);
}

bool AML::FileExists(const char* path)
{
    if(!path || !path[0]) return false;
    return (access(path, F_OK) == 0);
}

size_t AML::FileSize(const char* path)
{
    if(!path || !path[0]) return 0;

    struct stat st;
    if(stat(path, &st) == 0) return st.st_size;
    return 0;
}

bool AML::IsDirectory(const char* path)
{
    if(!path || !path[0]) return false;

    struct stat st;
    return (stat(path, &st) == 0 && S_ISDIR(st.st_mode));
}

bool AML::RemoveFile(const char* path)
{
    return (unlink(path) == 0);
}

bool AML::RemoveDir(const char* path, bool recursive)
{
    if (!recursive) return (rmdir(path) == 0);

    DIR *dir = opendir(path);
    if (!dir) return false;

    struct dirent *entry;
    char fullPath[512];

    while((entry = readdir(dir)) != NULL)
    {
        if(strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) continue;

        snprintf(fullPath, sizeof(fullPath), "%s/%s", path, entry->d_name);
        if(entry->d_type == DT_DIR)
        {
            RemoveDir(fullPath, true);
        }
        else
        {
            unlink(fullPath);
        }
    }
    closedir(dir);
    return (rmdir(path) == 0);
}

bool AML::CreateDirRecursive(const char* path)
{
    if(!path || !path[0]) return false;
    if(IsDirectory(path)) return true;

    std::string tmp(path);
    while(tmp.size() > 1 && tmp.back() == '/') tmp.pop_back();
    if(tmp == "/") return true;

    for(size_t i = 1; i < tmp.size(); ++i)
    {
        if(tmp[i] == '/')
        {
            tmp[i] = 0;
            mkdir(tmp.c_str(), 0777);
            tmp[i] = '/';
            while(i + 1 < tmp.size() && tmp[i + 1] == '/') ++i;
        }
    }
    return (mkdir(tmp.c_str(), 0777) == 0 || (errno == EEXIST && IsDirectory(tmp.c_str())));
}

// The visible screen. Global refs are never deleted, a mod may still hold one from an earlier call
jobject AML::GetCurrentActivity()
{
    JNIEnv* env = GetCurrentJNI();
    if(!env) return ::GetCurrentActivity();
    auto visible = MakeJNILocalRef(env, GetVisibleActivity(env));
    if(!visible.Get()) return NULL;

    static std::mutex refsMutex;
    static std::vector<jobject> refs;
    std::lock_guard<std::mutex> lock(refsMutex);
    for(jobject ref : refs)
    {
        if(env->IsSameObject(ref, visible.Get())) return ref;
    }
    jobject ref = env->NewGlobalRef(visible.Get());
    if(ref) refs.push_back(ref);
    return ref;
}

void AML::GetNewsString(char* buf, size_t len)
{
    CopyNewsString(buf, len);
}

int AML::GetAndroidSystemResID(const char* innerClass, const char* fieldName)
{
    JNIEnv* env = GetCurrentJNI();
    if(!env || !innerClass || !fieldName) return 0;

    char classPath[128];
    snprintf(classPath, sizeof(classPath), "android/R$%s", innerClass);

    jclass rClass = env->FindClass(classPath);
    if(!rClass)
    {
        env->ExceptionClear();
        return 0;
    }

    int resId = 0;
    jfieldID fieldId = env->GetStaticFieldID(rClass, fieldName, "I");
    if(fieldId)
    {
        resId = env->GetStaticIntField(rClass, fieldId);
    }
    else
    {
        env->ExceptionClear();
    }

    env->DeleteLocalRef(rClass);
    return resId;
}

int AML::ListDir(const char* path, ListDirCallback cb, void* data)
{
    DIR* dir = opendir(path);
    if(!dir) return -1;

    int count = 0;
    struct dirent* entry;
    while( (entry = readdir(dir)) != NULL )
    {
        if(strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) continue;

        bool isDir = (entry->d_type == DT_DIR);
        if(entry->d_type == DT_UNKNOWN)
        {
            char full[512];
            snprintf(full, sizeof(full), "%s/%s", path, entry->d_name);
            struct stat st;
            isDir = (stat(full, &st) == 0 && S_ISDIR(st.st_mode));
        }
        if(cb) cb(entry->d_name, isDir, data);
        ++count;
    }
    closedir(dir);
    return count;
}

int AML::ReadFileToBuffer(const char* path, char* out, size_t maxLen)
{
    if(!path || !path[0] || !out || maxLen == 0) return -1;

    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if(fd < 0) return -1;

    size_t total = 0;
    while(total < maxLen)
    {
        ssize_t r = read(fd, out + total, maxLen - total);
        if(r > 0) total += (size_t)r;
        else if(r == 0) break;
        else if(errno != EINTR)
        {
            close(fd);
            return -1;
        }
    }
    close(fd);
    return (int)total;
}

bool AML::WriteBufferToFile(const char* path, const void* buf, size_t len)
{
    if(!path || !path[0] || (!buf && len > 0)) return false;

    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if(fd < 0) return false;

    size_t written = 0;
    while(written < len)
    {
        ssize_t w = write(fd, (const char*)buf + written, len - written);
        if(w > 0) written += (size_t)w;
        else if(w < 0 && errno == EINTR) continue;
        else
        {
            close(fd);
            return false;
        }
    }
    return (close(fd) == 0);
}

bool AML::MoveFile(const char* src, const char* dst)
{
    if(!src || !dst || !src[0] || !dst[0]) return false;

    // rename() works if src and dst are on the same filesystem
    if(rename(src, dst) == 0) return true;

    struct stat st;
    if(stat(src, &st) != 0) return false;

    int inFd = open(src, O_RDONLY);
    if(inFd < 0) return false;

    int outFd = open(dst, O_WRONLY | O_CREAT | O_TRUNC, st.st_mode & 0777);
    if(outFd < 0)
    {
        close(inFd);
        return false;
    }

    bool ok = true;
    char buf[16384];
    while(true)
    {
        ssize_t r = read(inFd, buf, sizeof(buf));
        if(r > 0)
        {
            ssize_t written = 0;
            while(written < r)
            {
                ssize_t w = write(outFd, buf + written, (size_t)(r - written));
                if(w > 0) written += w;
                else if(w < 0 && errno == EINTR) continue;
                else
                {
                    ok = false;
                    break;
                }
            }
            if(!ok) break;
        }
        else if(r == 0)
        {
            break;
        }
        else if(errno != EINTR)
        {
            ok = false;
            break;
        }
    }

    if(close(inFd) != 0) ok = false;
    if(close(outFd) != 0) ok = false;

    if(ok && unlink(src) == 0) return true;

    unlink(dst);
    return false;
}

time_t AML::GetFileModTime(const char* path)
{
    struct stat st;
    if(stat(path, &st) != 0) return (time_t)-1;
    return st.st_mtime;
}

void AML::OpenURL(const char* url)
{
    if(!url || !url[0]) return;

    JNIEnv* env = GetCurrentJNI();
    if(!env) return;

    auto activity = MakeJNILocalRef(env, GetVisibleActivity(env));
    jobject ctx = activity.Get();
    if(!ctx) return;

    auto intentClass = MakeJNILocalRef(env, env->FindClass("android/content/Intent"));
    if(!intentClass.Get()) { if(env->ExceptionCheck()) env->ExceptionClear(); return; }
    jfieldID actionView = env->GetStaticFieldID(intentClass.Get(), "ACTION_VIEW", "Ljava/lang/String;");
    if(!actionView)
    {
        if(env->ExceptionCheck()) env->ExceptionClear();
        return;
    }
    auto action = MakeJNILocalRef(env, (jstring)env->GetStaticObjectField(intentClass.Get(), actionView));

    jmethodID ctor = env->GetMethodID(intentClass.Get(), "<init>", "(Ljava/lang/String;Landroid/net/Uri;)V");

    auto uriClass = MakeJNILocalRef(env, env->FindClass("android/net/Uri"));
    if(!action.Get() || !ctor || !uriClass.Get())
    {
        if(env->ExceptionCheck()) env->ExceptionClear();
        return;
    }
    jmethodID parse = env->GetStaticMethodID(uriClass.Get(), "parse", "(Ljava/lang/String;)Landroid/net/Uri;");
    auto jUrl = MakeJNILocalRef(env, env->NewStringUTF(url));
    if(!parse || !jUrl.Get())
    {
        if(env->ExceptionCheck()) env->ExceptionClear();
        return;
    }
    auto uri = MakeJNILocalRef(env, env->CallStaticObjectMethod(uriClass.Get(), parse, jUrl.Get()));
    if(env->ExceptionCheck()) env->ExceptionClear();
    if(!uri.Get())
    {
        return;
    }

    auto intent = MakeJNILocalRef(env, env->NewObject(intentClass.Get(), ctor, action.Get(), uri.Get()));
    if(env->ExceptionCheck()) env->ExceptionClear();
    if(!intent.Get())
    {
        return;
    }

    auto ctxClass = MakeJNILocalRef(env, env->GetObjectClass(ctx));
    if(env->ExceptionCheck()) env->ExceptionClear();
    jmethodID startAct = ctxClass.Get() ? env->GetMethodID(ctxClass.Get(), "startActivity", "(Landroid/content/Intent;)V") : NULL;
    if(ctxClass.Get() && startAct) env->CallVoidMethod(ctx, startAct, intent.Get());
    if(env->ExceptionCheck()) env->ExceptionClear();
}

jobject AML::CallStaticJavaMethod(const char* cls, const char* method, const char* sig, ...)
{
    JNIEnv* env = GetCurrentJNI();
    if(!env) return NULL;

    jclass jcls = env->FindClass(cls);
    if(!jcls || env->ExceptionCheck())
    {
        env->ExceptionClear();
        return NULL;
    }

    jmethodID mid = env->GetStaticMethodID(jcls, method, sig);
    if(!mid || env->ExceptionCheck())
    {
        env->ExceptionClear();
        env->DeleteLocalRef(jcls);
        return NULL;
    }

    va_list args;
    va_start(args, sig);
    jobject result = env->CallStaticObjectMethodV(jcls, mid, args);
    va_end(args);

    if(env->ExceptionCheck())
    {
        env->ExceptionClear();
        env->DeleteLocalRef(jcls);
        return NULL;
    }
    env->DeleteLocalRef(jcls);
    return result; 
}

jobject AML::GetStaticJavaField(const char* cls, const char* field, const char* sig)
{
    JNIEnv* env = GetCurrentJNI();
    if(!env) return NULL;

    jclass jcls = env->FindClass(cls);
    if(!jcls || env->ExceptionCheck())
    {
        env->ExceptionClear();
        return NULL;
    }

    jfieldID fid = env->GetStaticFieldID(jcls, field, sig);
    if(!fid || env->ExceptionCheck())
    {
        env->ExceptionClear();
        env->DeleteLocalRef(jcls);
        return NULL;
    }

    jobject result = env->GetStaticObjectField(jcls, fid);
    if(env->ExceptionCheck())
    {
        env->ExceptionClear();
        env->DeleteLocalRef(jcls);
        return NULL;
    }

    env->DeleteLocalRef(jcls);
    return result;
}

bool AML::SetStaticJavaField(const char* cls, const char* field, const char* sig, jobject value)
{
    JNIEnv* env = GetCurrentJNI();
    if(!env) return false;

    jclass jcls = env->FindClass(cls);
    if(!jcls || env->ExceptionCheck())
    {
        env->ExceptionClear();
        return false;
    }

    jfieldID fid = env->GetStaticFieldID(jcls, field, sig);
    if(!fid || env->ExceptionCheck())
    {
        env->ExceptionClear();
        env->DeleteLocalRef(jcls);
        return false;
    }

    env->SetStaticObjectField(jcls, fid, value);
    if(env->ExceptionCheck())
    {
        env->ExceptionClear();
        env->DeleteLocalRef(jcls);
        return false;
    }
    env->DeleteLocalRef(jcls);
    return true;
}

int AML::GetFailedModsCount()
{
    return g_nFailedToLoad;
}

bool AML::IsFileDownloadsEnabled()
{
    return g_bEnableFileDownloads;
}

bool AML::IsMLSInManualSave()
{
    return g_bMLSOnlyManualSaves;
}

int AML::GetDownloadTimeout()
{
    return g_nDownloadTimeout;
}

void AML::ListMods(ListModsCallback cb, void* data, bool startWithLatest)
{
    modlist->ListMods(cb, data, startWithLatest);
}

bool AML::IsMainThread()
{
    return (gettid() == g_MainThreadID);
}

void AML::DataMD5(void* data, size_t len, char* out, size_t out_len)
{
    if(!out || out_len < MINIMUM_MD5_BUF_SIZE) return;

    out[0] = 0;
    if(!data && len > 0) return;

    JMD5 md5;
    md5.Reset();
    if(len > 0) md5.Update(data, len);
    md5.Get(out, out_len);
}

int AML::GetLatestDownloadErrorCode()
{
    return g_nLatestDownloadErrorCode;
}

int AML::GetCPUCores()
{
    long n = sysconf(_SC_NPROCESSORS_CONF);
    if(n < 1) n = sysconf(_SC_NPROCESSORS_ONLN);
    return ( (n < 1) ? 1 : (int)n ); 
}

const char* AML::GetAppVersionName()
{
    InitAppPackageInfo();
    return g_szAppVersionName;
}

int64_t AML::GetAppVersionCode()
{
    InitAppPackageInfo();
    return g_nAppVersionCode;
}

const char* AML::GetApkPath()
{
    InitAppPackageInfo();
    return g_szApkPath;
}

const char* AML::GetApkMD5()
{
    InitAppPackageInfo();
    static std::atomic<bool> bApkMd5Ready(false);
    if(!bApkMd5Ready && g_szApkPath[0] != 0)
    {
        static std::mutex apkMd5Mutex;
        std::lock_guard<std::mutex> lock(apkMd5Mutex);
        if(!bApkMd5Ready)
        {
            FileMD5(g_szApkPath, g_szApkMD5, sizeof(g_szApkMD5));
            if(g_szApkMD5[0] != 0) bApkMd5Ready = true;
        }
    }
    return g_szApkMD5;
}

#include "interfaces.h"
void AML::ListInterfaces(ListInterfacesCallback cb, void* data)
{
    interfaces->ListInterfaces(cb, data);
}

uint32_t AML::GetStringHash(const char* str, size_t len)
{
    if(!len) len = strlen(str);
    
    const uint8_t* data = (const uint8_t*)str;
    const int nblocks = len / 4;
    uint32_t h1 = 0xDEADBEEF; // constant seed for AMLs Murmur3 implementation

    const uint32_t c1 = 0xCC9E2D51, c2 = 0x1B873593;

    const uint32_t* blocks = (const uint32_t*)(data + nblocks * 4);

    for(int i = -nblocks; i; ++i)
    {
        uint32_t k1 = blocks[i];

        k1 *= c1;
        k1 = (k1 << 15) | (k1 >> 17);
        k1 *= c2;

        h1 ^= k1;
        h1 = (h1 << 13) | (h1 >> 19);
        h1 = h1 * 5 + 0xE6546B64;
    }

    const uint8_t* tail = (const uint8_t*)(data + nblocks * 4);
    uint32_t k1 = 0;

    switch(len & 3)
    {
        case 3: k1 ^= tail[2] << 16;
        case 2: k1 ^= tail[1] << 8;
        case 1: k1 ^= tail[0];
                k1 *= c1; 
                k1 = (k1 << 15) | (k1 >> 17); 
                k1 *= c2; 
                h1 ^= k1;
    };

    h1 ^= len;
    h1 ^= h1 >> 16;
    h1 *= 0x85EBCA6B;
    h1 ^= h1 >> 13;
    h1 *= 0xC2B2AE35;
    h1 ^= h1 >> 16;

    return h1;
}

uint32_t AML::GetCRC32(const void* str, size_t len)
{
    if(!str || !len) return 0;

    static uint32_t crcTable[256];
    static const uint32_t* table = []()
    {
        for(uint32_t i = 0; i < 256; ++i)
        {
            uint32_t c = i;
            for(int j = 0; j < 8; ++j) c = (c & 1) ? ((c >> 1) ^ 0xEDB88320) : (c >> 1);
            crcTable[i] = c;
        }
        return crcTable;
    }();

    const uint8_t* bytes = (const uint8_t*)str;
    uint32_t crc = 0xFFFFFFFF;
    for(size_t i = 0; i < len; ++i)
    {
        crc = (crc >> 8) ^ table[(crc ^ bytes[i]) & 0xFF];
    }
    return ~crc;
}

static std::mutex g_ClipboardMutex, g_ClipboardJNIMutex;
static std::string g_szClipboardText;
static bool g_bClipboardKnown = false;
static std::atomic<bool> g_bClipboardFetching(false);
static jobject g_ClipboardManager = NULL;
static jclass g_ClipDataClass = NULL;
static jmethodID g_GetPrimaryClipMethod, g_SetPrimaryClipMethod, g_NewPlainTextMethod, g_GetItemCountMethod, g_GetItemAtMethod, g_GetTextMethod, g_ToStringMethod;
static bool InitClipboardJNI(JNIEnv* env)
{
    if(g_ClipboardManager) return true;

    jobject context = ::GetCurrentContext();
    if(!context) return false;

    auto contextCls = MakeJNILocalRef(env, env->GetObjectClass(context));
    jmethodID getSystemService = contextCls.Get() ? env->GetMethodID(contextCls.Get(), "getSystemService", "(Ljava/lang/String;)Ljava/lang/Object;") : NULL;
    auto serviceName = MakeJNILocalRef(env, env->NewStringUTF("clipboard"));
    if(!getSystemService || !serviceName.Get())
    {
        if(env->ExceptionCheck()) env->ExceptionClear();
        return false;
    }
    auto manager = MakeJNILocalRef(env, env->CallObjectMethod(context, getSystemService, serviceName.Get()));
    if(env->ExceptionCheck()) env->ExceptionClear();

    auto managerCls = MakeJNILocalRef(env, env->FindClass("android/content/ClipboardManager"));
    auto clipDataCls = MakeJNILocalRef(env, env->FindClass("android/content/ClipData"));
    auto clipItemCls = MakeJNILocalRef(env, env->FindClass("android/content/ClipData$Item"));
    auto charSeqCls = MakeJNILocalRef(env, env->FindClass("java/lang/CharSequence"));
    if(!manager.Get() || !managerCls.Get() || !clipDataCls.Get() || !clipItemCls.Get() || !charSeqCls.Get())
    {
        if(env->ExceptionCheck()) env->ExceptionClear();
        return false;
    }

    g_GetPrimaryClipMethod = env->GetMethodID(managerCls.Get(), "getPrimaryClip", "()Landroid/content/ClipData;");
    g_SetPrimaryClipMethod = env->GetMethodID(managerCls.Get(), "setPrimaryClip", "(Landroid/content/ClipData;)V");
    g_NewPlainTextMethod = env->GetStaticMethodID(clipDataCls.Get(), "newPlainText", "(Ljava/lang/CharSequence;Ljava/lang/CharSequence;)Landroid/content/ClipData;");
    g_GetItemCountMethod = env->GetMethodID(clipDataCls.Get(), "getItemCount", "()I");
    g_GetItemAtMethod = env->GetMethodID(clipDataCls.Get(), "getItemAt", "(I)Landroid/content/ClipData$Item;");
    g_GetTextMethod = env->GetMethodID(clipItemCls.Get(), "getText", "()Ljava/lang/CharSequence;");
    g_ToStringMethod = env->GetMethodID(charSeqCls.Get(), "toString", "()Ljava/lang/String;");
    if(!g_GetPrimaryClipMethod || !g_SetPrimaryClipMethod || !g_NewPlainTextMethod || !g_GetItemCountMethod ||
       !g_GetItemAtMethod || !g_GetTextMethod || !g_ToStringMethod)
    {
        if(env->ExceptionCheck()) env->ExceptionClear();
        return false;
    }

    g_ClipDataClass = (jclass)env->NewGlobalRef(clipDataCls.Get());
    g_ClipboardManager = env->NewGlobalRef(manager.Get());
    return true;
}
static void RunClipboardTask(void (*fn)(void*), void* data)
{
    if(!::PushToJavaUIThread(fn, data)) std::thread(fn, data).detach();
}
static void FetchClipboard()
{
    JNIEnv* env = GetCurrentJNI();
    if(!env) return;

    std::lock_guard<std::mutex> jlock(g_ClipboardJNIMutex);
    if(!InitClipboardJNI(env)) return;

    std::string text;
    auto clip = MakeJNILocalRef(env, env->CallObjectMethod(g_ClipboardManager, g_GetPrimaryClipMethod));
    if(!env->ExceptionCheck() && clip.Get() && env->CallIntMethod(clip.Get(), g_GetItemCountMethod) > 0 && !env->ExceptionCheck())
    {
        auto item = MakeJNILocalRef(env, env->CallObjectMethod(clip.Get(), g_GetItemAtMethod, 0));
        auto seq = MakeJNILocalRef(env, (!env->ExceptionCheck() && item.Get()) ? env->CallObjectMethod(item.Get(), g_GetTextMethod) : NULL);
        auto str = MakeJNILocalRef(env, (!env->ExceptionCheck() && seq.Get()) ? (jstring)env->CallObjectMethod(seq.Get(), g_ToStringMethod) : NULL);
        const char* szStr = (!env->ExceptionCheck() && str.Get()) ? env->GetStringUTFChars(str.Get(), NULL) : NULL;
        if(szStr)
        {
            text = szStr;
            env->ReleaseStringUTFChars(str.Get(), szStr);
        }
    }
    if(env->ExceptionCheck())
    {
        env->ExceptionClear();
        return;
    }

    std::lock_guard<std::mutex> lock(g_ClipboardMutex);
    g_szClipboardText = text;
    g_bClipboardKnown = true;
}
static void ClipboardFetchTask(void*)
{
    FetchClipboard();
    g_bClipboardFetching = false;
}
static void ClipboardSetTask(void* data)
{
    char* text = (char*)data;
    DEFER(free(text));

    JNIEnv* env = GetCurrentJNI();
    if(!env) return;

    std::lock_guard<std::mutex> jlock(g_ClipboardJNIMutex);
    if(!InitClipboardJNI(env)) return;

    auto label = MakeJNILocalRef(env, env->NewStringUTF(""));
    auto jText = MakeJNILocalRef(env, env->NewStringUTF(text));
    if(!label.Get() || !jText.Get())
    {
        if(env->ExceptionCheck()) env->ExceptionClear();
        return;
    }
    auto clip = MakeJNILocalRef(env, env->CallStaticObjectMethod(g_ClipDataClass, g_NewPlainTextMethod, label.Get(), jText.Get()));
    if(!env->ExceptionCheck() && clip.Get()) env->CallVoidMethod(g_ClipboardManager, g_SetPrimaryClipMethod, clip.Get());
    if(env->ExceptionCheck())
    {
        env->ExceptionClear();
        return;
    }

    // A fetch queued before this task could have put the old text back
    std::lock_guard<std::mutex> lock(g_ClipboardMutex);
    g_szClipboardText = text;
    g_bClipboardKnown = true;
}

void AML::SetClipboardText(const char* text)
{
    if(!text) text = "";
    {
        std::lock_guard<std::mutex> lock(g_ClipboardMutex);
        g_szClipboardText = text;
        g_bClipboardKnown = true;
    }
    char* copy = strdup(text);
    if(copy) RunClipboardTask(ClipboardSetTask, copy);
}

bool AML::GetClipboardText(char* buf, size_t len, bool now)
{
    if(now) FetchClipboard();
    else if(!g_bClipboardFetching.exchange(true)) RunClipboardTask(ClipboardFetchTask, NULL);
    if(!buf || !len) return false;

    std::lock_guard<std::mutex> lock(g_ClipboardMutex);
    snprintf(buf, len, "%s", g_szClipboardText.c_str());
    return g_bClipboardKnown;
}

static char g_szSystemLanguage[32] = "";
const char* AML::GetSystemLanguage()
{
    if(g_szSystemLanguage[0] == 0)
    {
        JNIEnv* env = GetCurrentJNI();
        if(!env) return "";

        auto localeCls = MakeJNILocalRef(env, env->FindClass("java/util/Locale"));
        jmethodID getDefault = localeCls.Get() ? env->GetStaticMethodID(localeCls.Get(), "getDefault", "()Ljava/util/Locale;") : NULL;
        if(!getDefault)
        {
            if(env->ExceptionCheck()) env->ExceptionClear();
            return "";
        }
        auto locale = MakeJNILocalRef(env, env->CallStaticObjectMethod(localeCls.Get(), getDefault));
        if(env->ExceptionCheck()) env->ExceptionClear();

        auto tag = MakeJNILocalRef(env, CallJavaMethod<jstring>(locale.Get(), "toLanguageTag", "()Ljava/lang/String;"));
        JUTFString szTag(tag.Get(), env);
        if(!szTag) return "";
        snprintf(g_szSystemLanguage, sizeof(g_szSystemLanguage), "%s", szTag.c_str());
    }
    return g_szSystemLanguage;
}

int AML::GetDisplayDPI()
{
    JNIEnv* env = GetCurrentJNI();
    auto dm = MakeJNILocalRef(env, GetDisplayMetrics(env));
    return dm.Get() ? env->GetIntField(dm.Get(), g_DensityDpiField) : 0;
}

static std::atomic<bool> g_bRefreshRateReady(false);
static jobject g_DisplayManager = NULL;
static jmethodID g_GetDisplayMethod = NULL, g_GetRefreshRateMethod = NULL;

float AML::GetRefreshRate()
{
    JNIEnv* env = GetCurrentJNI();
    if(!env) return 0.0f;

    if(!g_bRefreshRateReady)
    {
        std::lock_guard<std::mutex> lock(g_DisplayMutex);
        if(!g_bRefreshRateReady)
        {
            if(!g_DisplayManager) g_DisplayManager = NewSystemServiceRef("display");
            if(!g_DisplayManager) return 0.0f;

            auto dmCls = MakeJNILocalRef(env, env->FindClass("android/hardware/display/DisplayManager"));
            auto dispCls = MakeJNILocalRef(env, env->FindClass("android/view/Display"));
            if(dmCls.Get()) g_GetDisplayMethod = env->GetMethodID(dmCls.Get(), "getDisplay", "(I)Landroid/view/Display;");
            if(dispCls.Get()) g_GetRefreshRateMethod = env->GetMethodID(dispCls.Get(), "getRefreshRate", "()F");
            if(env->ExceptionCheck()) env->ExceptionClear();
            if(!g_GetDisplayMethod || !g_GetRefreshRateMethod) return 0.0f;

            g_bRefreshRateReady = true;
        }
    }

    auto display = MakeJNILocalRef(env, env->CallObjectMethod(g_DisplayManager, g_GetDisplayMethod, (jint)0)); // Display.DEFAULT_DISPLAY
    if(env->ExceptionCheck() || !display.Get())
    {
        env->ExceptionClear();
        return 0.0f;
    }

    float rate = env->CallFloatMethod(display.Get(), g_GetRefreshRateMethod);
    if(env->ExceptionCheck())
    {
        env->ExceptionClear();
        return 0.0f;
    }
    return rate;
}

static void KeepScreenOnTask(void* data)
{
    JNIEnv* env = GetCurrentJNI();
    if(!env) return;
    auto activity = MakeJNILocalRef(env, GetVisibleActivity(env));
    if(!activity.Get()) return;

    auto window = MakeJNILocalRef(env, CallJavaMethod<jobject>(activity.Get(), "getWindow", "()Landroid/view/Window;"));
    CallJavaMethod<void>(window.Get(), data ? "addFlags" : "clearFlags", "(I)V", (jint)0x80); // FLAG_KEEP_SCREEN_ON
}
bool AML::SetKeepScreenOn(bool keepOn)
{
    return ::PushToJavaUIThread(KeepScreenOnTask, keepOn ? (void*)1 : NULL);
}

void AML::ShareText(const char* text, const char* title)
{
    if(!text) return;

    JNIEnv* env = GetCurrentJNI();
    if(!env) return;
    auto visible = MakeJNILocalRef(env, GetVisibleActivity(env));
    jobject activity = visible.Get();
    if(!activity) return;

    auto intentClass = MakeJNILocalRef(env, env->FindClass("android/content/Intent"));
    jmethodID ctor = intentClass.Get() ? env->GetMethodID(intentClass.Get(), "<init>", "(Ljava/lang/String;)V") : NULL;
    jmethodID createChooser = intentClass.Get() ? env->GetStaticMethodID(intentClass.Get(), "createChooser", "(Landroid/content/Intent;Ljava/lang/CharSequence;)Landroid/content/Intent;") : NULL;
    auto action = MakeJNILocalRef(env, env->NewStringUTF("android.intent.action.SEND"));
    auto type = MakeJNILocalRef(env, env->NewStringUTF("text/plain"));
    auto extraText = MakeJNILocalRef(env, env->NewStringUTF("android.intent.extra.TEXT"));
    auto jText = MakeJNILocalRef(env, env->NewStringUTF(text));
    auto jTitle = MakeJNILocalRef(env, title ? env->NewStringUTF(title) : NULL);
    if(!ctor || !createChooser || !action.Get() || !type.Get() || !extraText.Get() || !jText.Get())
    {
        if(env->ExceptionCheck()) env->ExceptionClear();
        return;
    }

    auto intent = MakeJNILocalRef(env, env->NewObject(intentClass.Get(), ctor, action.Get()));
    if(env->ExceptionCheck()) env->ExceptionClear();
    if(!intent.Get()) return;

    MakeJNILocalRef(env, CallJavaMethod<jobject>(intent.Get(), "setType", "(Ljava/lang/String;)Landroid/content/Intent;", type.Get()));
    MakeJNILocalRef(env, CallJavaMethod<jobject>(intent.Get(), "putExtra", "(Ljava/lang/String;Ljava/lang/String;)Landroid/content/Intent;", extraText.Get(), jText.Get()));

    auto chooser = MakeJNILocalRef(env, env->CallStaticObjectMethod(intentClass.Get(), createChooser, intent.Get(), jTitle.Get()));
    if(env->ExceptionCheck()) env->ExceptionClear();
    CallJavaMethod<void>(activity, "startActivity", "(Landroid/content/Intent;)V", chooser.Get() ? chooser.Get() : intent.Get());
}

static char g_szDeviceManufacturer[92] = "", g_szDeviceModel[92] = ""; // PROPERTY_VALUE_MAX
const char* AML::GetDeviceManufacturer()
{
    if(g_szDeviceManufacturer[0] == 0) __system_property_get("ro.product.manufacturer", g_szDeviceManufacturer);
    return g_szDeviceManufacturer;
}

const char* AML::GetDeviceModel()
{
    if(g_szDeviceModel[0] == 0) __system_property_get("ro.product.model", g_szDeviceModel);
    return g_szDeviceModel;
}

uint64_t AML::GetTotalRAM()
{
    return (uint64_t)sysconf(_SC_PHYS_PAGES) * (uint64_t)sysconf(_SC_PAGESIZE);
}

uint64_t AML::GetAvailableRAM()
{
    // MemAvailable counts reclaimable cache too, _SC_AVPHYS_PAGES does not
    FILE* f = fopen("/proc/meminfo", "r");
    if(f)
    {
        char line[128];
        unsigned long long kb = 0;
        while(fgets(line, sizeof(line), f))
        {
            if(sscanf(line, "MemAvailable: %llu kB", &kb) == 1) break;
        }
        fclose(f);
        if(kb) return (uint64_t)kb * 1024;
    }
    return (uint64_t)sysconf(_SC_AVPHYS_PAGES) * (uint64_t)sysconf(_SC_PAGESIZE);
}

int AML::GetThermalStatus()
{
    if(g_nAndroidSDKVersion < 29) return -1;
    static jobject powerManager = NewSystemServiceRef("power");
    return powerManager ? CallJavaMethod<jint>(powerManager, "getCurrentThermalStatus", "()I") : -1;
}

bool AML::IsCharging()
{
    if(g_nAndroidSDKVersion < 23) return false;
    static jobject batteryManager = NewSystemServiceRef("batterymanager");
    return batteryManager && CallJavaMethod<jboolean>(batteryManager, "isCharging", "()Z");
}

// Dialogs and lifecycle are java/net/rusjj/aml/Bridge.java, rebuild its DEX with java/build_dex.ps1
enum eDialogKind { DIALOG_ALERT = 0, DIALOG_INPUT, DIALOG_CONFIRM, DIALOG_CHOICE, DIALOG_MULTICHOICE, DIALOG_SLIDER, DIALOG_KINDS };
static const char* const g_DialogMethods[DIALOG_KINDS][2] =
{
    { "showAlert",       "([B[B[B[I[BJ)V" },
    { "showInput",       "([B[B[BI[I[BJ)V" },
    { "showConfirm",     "([B[B[B[B[I[BJ)V" },
    { "showChoice",      "([B[[BI[I[BJ)V" },
    { "showMultiChoice", "([B[[B[Z[I[BJ)V" },
    { "showSlider",      "([BIII[I[BJ)V" },
};
struct SDialogTask
{
    int kind;
    void* cb;
    void* data;
    jint style[14]; // Bridge.java's Style
    std::string font;
    std::string title;
    std::vector<std::string> strs; // Alert: message, button. Input: text, hint. Confirm: message, yes, no. Choices: items
    std::vector<jboolean> checked;
    int i0, i1, i2; // Input: inputType. Choice: selected. Slider: min, max, value
};
static std::mutex g_BridgeMutex;
static jobject g_BridgeObject = NULL;
static jmethodID g_DialogsMethodIDs[DIALOG_KINDS];

static void FinishDialog(SDialogTask* task, bool ok, int value, const std::string& bytes)
{
    if(task->cb) switch(task->kind)
    {
        case DIALOG_INPUT: ((IAML::InputDialogCallback)task->cb)(ok ? bytes.c_str() : NULL, task->data); break;
        case DIALOG_CONFIRM: ((IAML::ConfirmDialogCallback)task->cb)(ok, task->data); break;
        case DIALOG_CHOICE: ((IAML::ChoiceDialogCallback)task->cb)(ok ? value : -1, task->data); break;
        case DIALOG_SLIDER: ((IAML::SliderDialogCallback)task->cb)(ok, ok ? value : task->i2, task->data); break;
        case DIALOG_MULTICHOICE:
        {
            int count = (int)task->strs.size();
            std::unique_ptr<bool[]> checked(new bool[count > 0 ? count : 1]);
            for(int i = 0; i < count; ++i) checked[i] = (i < (int)bytes.size() && bytes[i] != 0);
            ((IAML::MultiChoiceDialogCallback)task->cb)(ok ? checked.get() : NULL, count, task->data);
            break;
        }
    }
    delete task;
}
static void JNICALL Bridge_OnDialogResult(JNIEnv* env, jclass, jlong id, jboolean ok, jint value, jbyteArray data)
{
    SDialogTask* task = (SDialogTask*)(uintptr_t)id;
    if(!task) return;

    std::string bytes;
    if(data)
    {
        bytes.resize(env->GetArrayLength(data));
        env->GetByteArrayRegion(data, 0, bytes.size(), (jbyte*)&bytes[0]);
    }
    FinishDialog(task, ok, value, bytes);
}
static void JNICALL Bridge_OnLifecycle(JNIEnv*, jclass, jint event);
static jmethodID g_GetVisibleMethod = NULL;
static jobject g_OverlayObject = NULL;
static struct { jmethodID add, setText, setPosition, setStyle, show, hide, remove; } g_OverlayMethods;
static bool InitOverlayJNI(JNIEnv* env, jobject bridge, jclass bridgeCls)
{
    jmethodID getOverlay = env->GetMethodID(bridgeCls, "getOverlay", "()Lnet/rusjj/aml/Overlay;");
    auto overlay = MakeJNILocalRef(env, getOverlay ? env->CallObjectMethod(bridge, getOverlay) : NULL);
    auto cls = MakeJNILocalRef(env, overlay.Get() ? env->GetObjectClass(overlay.Get()) : NULL);
    if(!cls.Get())
    {
        if(env->ExceptionCheck()) env->ExceptionClear();
        return false;
    }
    g_OverlayMethods.add = env->GetMethodID(cls.Get(), "add", "(I[BFF[I[B)V");
    g_OverlayMethods.setText = env->GetMethodID(cls.Get(), "setText", "(I[B)V");
    g_OverlayMethods.setPosition = env->GetMethodID(cls.Get(), "setPosition", "(IFF)V");
    g_OverlayMethods.setStyle = env->GetMethodID(cls.Get(), "setStyle", "(I[I[B)V");
    g_OverlayMethods.show = env->GetMethodID(cls.Get(), "show", "(IIII)V");
    g_OverlayMethods.hide = env->GetMethodID(cls.Get(), "hide", "(IIIZ)V");
    g_OverlayMethods.remove = env->GetMethodID(cls.Get(), "remove", "(I)V");
    if(!g_OverlayMethods.add || !g_OverlayMethods.setText || !g_OverlayMethods.setPosition || !g_OverlayMethods.setStyle ||
       !g_OverlayMethods.show || !g_OverlayMethods.hide || !g_OverlayMethods.remove)
    {
        if(env->ExceptionCheck()) env->ExceptionClear();
        return false;
    }
    g_OverlayObject = env->NewGlobalRef(overlay.Get());
    return g_OverlayObject != NULL;
}
static bool InitBridgeJNI(JNIEnv* env)
{
    if(g_BridgeObject) return true;

    jobject context = ::GetCurrentContext();
    if(!context) return false;
    jobject obj = ::InjectSmaliDEX(env, g_BridgeDex, sizeof(g_BridgeDex), "net.rusjj.aml.Bridge");
    if(!obj) return false;

    auto cls = MakeJNILocalRef(env, env->GetObjectClass(obj));
    if(!cls.Get()) return false;
    for(int i = 0; i < DIALOG_KINDS; ++i)
    {
        g_DialogsMethodIDs[i] = env->GetMethodID(cls.Get(), g_DialogMethods[i][0], g_DialogMethods[i][1]);
        if(!g_DialogsMethodIDs[i])
        {
            if(env->ExceptionCheck()) env->ExceptionClear();
            return false;
        }
    }
    jmethodID init = env->GetMethodID(cls.Get(), "init", "(Landroid/content/Context;)V");
    g_GetVisibleMethod = env->GetMethodID(cls.Get(), "getVisible", "()Landroid/app/Activity;");
    JNINativeMethod natives[] =
    {
        { "onResult", "(JZI[B)V", (void*)Bridge_OnDialogResult },
        { "onLifecycle", "(I)V", (void*)Bridge_OnLifecycle },
    };
    if(!init || !g_GetVisibleMethod || !InitOverlayJNI(env, obj, cls.Get()) || env->RegisterNatives(cls.Get(), natives, 2) != JNI_OK)
    {
        if(env->ExceptionCheck()) env->ExceptionClear();
        return false;
    }
    env->CallVoidMethod(obj, init, context);
    if(env->ExceptionCheck())
    {
        env->ExceptionDescribe();
        env->ExceptionClear();
        return false;
    }
    g_BridgeObject = obj;
    return true;
}
// A local ref, the first activity AML has found if the bridge is not there
static jobject GetVisibleActivity(JNIEnv* env)
{
    std::lock_guard<std::mutex> lock(g_BridgeMutex);
    if(InitBridgeJNI(env))
    {
        jobject visible = env->CallObjectMethod(g_BridgeObject, g_GetVisibleMethod);
        if(env->ExceptionCheck()) env->ExceptionClear();
        else if(visible) return visible;
    }
    jobject first = ::GetCurrentActivity();
    return first ? env->NewLocalRef(first) : NULL;
}
static jbyteArray NewUTF8ByteArray(JNIEnv* env, const std::string& str)
{
    jbyteArray arr = env->NewByteArray(str.size());
    if(arr) env->SetByteArrayRegion(arr, 0, str.size(), (const jbyte*)str.data());
    return arr;
}
static jobjectArray NewUTF8ByteArrays(JNIEnv* env, const std::vector<std::string>& strs)
{
    auto byteArrCls = MakeJNILocalRef(env, env->FindClass("[B"));
    jobjectArray arr = byteArrCls.Get() ? env->NewObjectArray(strs.size(), byteArrCls.Get(), NULL) : NULL;
    for(size_t i = 0; arr && i < strs.size(); ++i)
    {
        auto item = MakeJNILocalRef(env, NewUTF8ByteArray(env, strs[i]));
        if(!item.Get())
        {
            env->DeleteLocalRef(arr);
            return NULL;
        }
        env->SetObjectArrayElement(arr, i, item.Get());
    }
    return arr;
}
static void DialogTask(void* data)
{
    SDialogTask* task = (SDialogTask*)data;
    JNIEnv* env = GetCurrentJNI();

    bool shown = false;
    if(env)
    {
        std::lock_guard<std::mutex> lock(g_BridgeMutex);
        if(!InitBridgeJNI(env)) logger->Error("Cannot show a dialog: Java bridge injection failed");
        else
        {
            jmethodID method = g_DialogsMethodIDs[task->kind];
            jlong id = (jlong)(uintptr_t)task;
            auto title = MakeJNILocalRef(env, NewUTF8ByteArray(env, task->title));
            auto s0 = MakeJNILocalRef(env, (task->strs.size() > 0) ? NewUTF8ByteArray(env, task->strs[0]) : NULL);
            auto s1 = MakeJNILocalRef(env, (task->strs.size() > 1) ? NewUTF8ByteArray(env, task->strs[1]) : NULL);
            auto s2 = MakeJNILocalRef(env, (task->strs.size() > 2) ? NewUTF8ByteArray(env, task->strs[2]) : NULL);
            auto style = MakeJNILocalRef(env, env->NewIntArray(14));
            if(style.Get()) env->SetIntArrayRegion(style.Get(), 0, 14, task->style);
            auto font = MakeJNILocalRef(env, NewUTF8ByteArray(env, task->font));
            if(title.Get() && style.Get() && font.Get() && !env->ExceptionCheck())
            {
                switch(task->kind)
                {
                    case DIALOG_ALERT:
                        env->CallVoidMethod(g_BridgeObject, method, title.Get(), s0.Get(), s1.Get(), style.Get(), font.Get(), id);
                        break;
                    case DIALOG_INPUT:
                        env->CallVoidMethod(g_BridgeObject, method, title.Get(), s0.Get(), s1.Get(), task->i0, style.Get(), font.Get(), id);
                        break;
                    case DIALOG_CONFIRM:
                        env->CallVoidMethod(g_BridgeObject, method, title.Get(), s0.Get(), s1.Get(), s2.Get(), style.Get(), font.Get(), id);
                        break;
                    case DIALOG_CHOICE:
                    {
                        auto items = MakeJNILocalRef(env, NewUTF8ByteArrays(env, task->strs));
                        if(items.Get()) env->CallVoidMethod(g_BridgeObject, method, title.Get(), items.Get(), task->i0, style.Get(), font.Get(), id);
                        break;
                    }
                    case DIALOG_MULTICHOICE:
                    {
                        auto items = MakeJNILocalRef(env, NewUTF8ByteArrays(env, task->strs));
                        auto checked = MakeJNILocalRef(env, env->NewBooleanArray(task->checked.size()));
                        if(checked.Get()) env->SetBooleanArrayRegion(checked.Get(), 0, task->checked.size(), task->checked.data());
                        if(items.Get() && checked.Get()) env->CallVoidMethod(g_BridgeObject, method, title.Get(), items.Get(), checked.Get(), style.Get(), font.Get(), id);
                        break;
                    }
                    case DIALOG_SLIDER:
                        env->CallVoidMethod(g_BridgeObject, method, title.Get(), task->i0, task->i1, task->i2, style.Get(), font.Get(), id);
                        break;
                }
                shown = !env->ExceptionCheck();
            }
            if(env->ExceptionCheck())
            {
                env->ExceptionDescribe();
                env->ExceptionClear();
            }
        }
    }

    // From here the task belongs to Bridge_OnDialogResult
    if(!shown) FinishDialog(task, false, 0, "");
}
// Into Bridge.java's Style
static void PackStyle(const DialogStyle* style, jint out[14], std::string& font)
{
    DialogStyle defaults;
    if(!style || style->structSize < (int)sizeof(DialogStyle)) style = &defaults;
    const float floats[] = { style->cornerRadius, style->borderWidth, style->dimAmount, style->textSize, style->titleSize, style->width };
    out[0] = style->baseTheme;
    out[1] = (jint)style->background;
    out[2] = (jint)style->text;
    out[3] = (jint)style->title;
    out[4] = (jint)style->accent;
    out[5] = (jint)style->border;
    memcpy(&out[6], floats, sizeof(floats));
    out[12] = style->gravity;
    out[13] = style->cancelable ? 1 : 0;
    font = style->font ? style->font : "";
}
static SDialogTask* NewDialogTask(int kind, const DialogStyle* style, const char* title, void* cb, void* data)
{
    SDialogTask* task = new SDialogTask();
    task->kind = kind;
    task->cb = cb;
    task->data = data;
    PackStyle(style, task->style, task->font);
    task->title = title ? title : "";
    task->i0 = task->i1 = task->i2 = 0;
    return task;
}
static void LaunchDialog(SDialogTask* task)
{
    if(!::PushToJavaUIThread(DialogTask, task)) DialogTask(task); // Dialogs post themselves to UI thread anyway
}
static void AddDialogItems(SDialogTask* task, const char** items, int count)
{
    for(int i = 0; items && i < count; ++i) task->strs.push_back(items[i] ? items[i] : "");
}

void AML::ShowInputDialog(const char* title, const char* text, InputDialogCallback cb, void* data, const char* hint, int inputType, int styleResource)
{
    DialogStyle style; style.baseTheme = styleResource;
    ShowInputDialog(&style, title, text, cb, data, hint, inputType);
}

void AML::ShowConfirmDialog(const char* title, const char* message, ConfirmDialogCallback cb, void* data, const char* yesText, const char* noText, int styleResource)
{
    DialogStyle style; style.baseTheme = styleResource;
    ShowConfirmDialog(&style, title, message, cb, data, yesText, noText);
}

void AML::ShowChoiceDialog(const char* title, const char** items, int count, ChoiceDialogCallback cb, void* data, int selected, int styleResource)
{
    DialogStyle style; style.baseTheme = styleResource;
    ShowChoiceDialog(&style, title, items, count, cb, data, selected);
}

void AML::ShowMultiChoiceDialog(const char* title, const char** items, int count, const bool* checked, MultiChoiceDialogCallback cb, void* data, int styleResource)
{
    DialogStyle style; style.baseTheme = styleResource;
    ShowMultiChoiceDialog(&style, title, items, count, checked, cb, data);
}

void AML::ShowSliderDialog(const char* title, int minValue, int maxValue, int value, SliderDialogCallback cb, void* data, int styleResource)
{
    DialogStyle style; style.baseTheme = styleResource;
    ShowSliderDialog(&style, title, minValue, maxValue, value, cb, data);
}

void AML::ShowDialog(const DialogStyle* style, const char* title, const char* message, const char* buttonText)
{
    SDialogTask* task = NewDialogTask(DIALOG_ALERT, style, title, NULL, NULL);
    task->strs = { message ? message : "", buttonText ? buttonText : "" };
    LaunchDialog(task);
}

void AML::ShowInputDialog(const DialogStyle* style, const char* title, const char* text, InputDialogCallback cb, void* data, const char* hint, int inputType)
{
    if(!cb) return;
    SDialogTask* task = NewDialogTask(DIALOG_INPUT, style, title, (void*)cb, data);
    task->strs = { text ? text : "", hint ? hint : "" };
    task->i0 = inputType;
    LaunchDialog(task);
}

void AML::ShowConfirmDialog(const DialogStyle* style, const char* title, const char* message, ConfirmDialogCallback cb, void* data, const char* yesText, const char* noText)
{
    if(!cb) return;
    SDialogTask* task = NewDialogTask(DIALOG_CONFIRM, style, title, (void*)cb, data);
    task->strs = { message ? message : "", yesText ? yesText : "", noText ? noText : "" };
    LaunchDialog(task);
}

void AML::ShowChoiceDialog(const DialogStyle* style, const char* title, const char** items, int count, ChoiceDialogCallback cb, void* data, int selected)
{
    if(!cb) return;
    SDialogTask* task = NewDialogTask(DIALOG_CHOICE, style, title, (void*)cb, data);
    AddDialogItems(task, items, count);
    task->i0 = (selected >= 0 && selected < (int)task->strs.size()) ? selected : -1;
    LaunchDialog(task);
}

void AML::ShowMultiChoiceDialog(const DialogStyle* style, const char* title, const char** items, int count, const bool* checked, MultiChoiceDialogCallback cb, void* data)
{
    if(!cb) return;
    SDialogTask* task = NewDialogTask(DIALOG_MULTICHOICE, style, title, (void*)cb, data);
    AddDialogItems(task, items, count);
    for(size_t i = 0; i < task->strs.size(); ++i) task->checked.push_back((checked && checked[i]) ? JNI_TRUE : JNI_FALSE);
    LaunchDialog(task);
}

void AML::ShowSliderDialog(const DialogStyle* style, const char* title, int minValue, int maxValue, int value, SliderDialogCallback cb, void* data)
{
    if(!cb) return;
    if(minValue > maxValue) std::swap(minValue, maxValue);
    SDialogTask* task = NewDialogTask(DIALOG_SLIDER, style, title, (void*)cb, data);
    task->i0 = minValue;
    task->i1 = maxValue;
    task->i2 = (value < minValue) ? minValue : (value > maxValue) ? maxValue : value;
    LaunchDialog(task);
}



static std::mutex g_LifecycleMutex;
static std::condition_variable g_LifecycleCV;
static std::deque<int> g_LifecycleEvents;
static std::vector<std::pair<IAML::LifecycleCallback, void*>> g_LifecycleListeners;
static std::atomic<bool> g_bLifecycleStarted(false), g_bAppForeground(true), g_bAppFocused(true);
static bool g_bLifecycleListening = false;
static void JNICALL Bridge_OnLifecycle(JNIEnv*, jclass, jint event)
{
    if(event == LIFECYCLE_PAUSE || event == LIFECYCLE_RESUME) g_bAppForeground = (event == LIFECYCLE_RESUME);
    else g_bAppFocused = (event == LIFECYCLE_FOCUS_GAINED);
    {
        std::lock_guard<std::mutex> lock(g_LifecycleMutex);
        if(!g_bLifecycleListening) return; // Bridge is used by dialogs only
        g_LifecycleEvents.push_back(event);
    }
    g_LifecycleCV.notify_one();
}
// Listeners run here, so a slow one never holds the game's UI thread
static void LifecycleThread()
{
    std::unique_lock<std::mutex> lock(g_LifecycleMutex);
    while(true)
    {
        g_LifecycleCV.wait(lock, []{ return !g_LifecycleEvents.empty(); });
        int event = g_LifecycleEvents.front();
        g_LifecycleEvents.pop_front();
        auto listeners = g_LifecycleListeners;
        lock.unlock();

        if(event == LIFECYCLE_FOCUS_GAINED)
        {
            bool clipboardUsed;
            {
                std::lock_guard<std::mutex> clipLock(g_ClipboardMutex);
                clipboardUsed = g_bClipboardKnown;
            }
            if(clipboardUsed && !g_bClipboardFetching.exchange(true)) RunClipboardTask(ClipboardFetchTask, NULL);
        }
        for(auto& l : listeners) l.first(event, l.second);
        lock.lock();
    }
}
static void LifecycleInitTask(void*)
{
    JNIEnv* env = GetCurrentJNI();
    if(!env || !::GetCurrentContext())
    {
        g_bLifecycleStarted = false; // Too early, the next call retries
        return;
    }

    std::lock_guard<std::mutex> lock(g_BridgeMutex);
    if(!InitBridgeJNI(env))
    {
        logger->Error("Cannot watch the app lifecycle: Java bridge injection failed");
        return;
    }
    {
        std::lock_guard<std::mutex> lifeLock(g_LifecycleMutex);
        g_bLifecycleListening = true;
    }
    std::thread(LifecycleThread).detach();
}
static void StartLifecycle()
{
    if(!g_bLifecycleStarted.exchange(true) && !::PushToJavaUIThread(LifecycleInitTask, NULL)) LifecycleInitTask(NULL);
}

void AML::AddLifecycleListener(LifecycleCallback cb, void* data)
{
    if(!cb) return;
    {
        std::lock_guard<std::mutex> lock(g_LifecycleMutex);
        g_LifecycleListeners.push_back({ cb, data });
    }
    StartLifecycle();
}

void AML::RemoveLifecycleListener(LifecycleCallback cb, void* data)
{
    std::lock_guard<std::mutex> lock(g_LifecycleMutex);
    for(auto it = g_LifecycleListeners.begin(); it != g_LifecycleListeners.end(); ++it)
    {
        if(it->first == cb && it->second == data)
        {
            g_LifecycleListeners.erase(it);
            return;
        }
    }
}

bool AML::IsAppInForeground()
{
    StartLifecycle();
    return g_bAppForeground;
}

bool AML::HasWindowFocus()
{
    StartLifecycle();
    return g_bAppFocused;
}



static std::atomic<int> g_nLastOverlayID(0);
static std::mutex g_OverlayMutex;
static std::unordered_map<int, std::string> g_OverlayTexts; // What Java has, an unchanged text is not sent again

// Locks the bridge until it goes out of scope, NULL env if there is no bridge
struct SOverlayCall
{
    std::lock_guard<std::mutex> lock;
    JNIEnv* env;
    SOverlayCall() : lock(g_BridgeMutex), env(GetCurrentJNI())
    {
        if(env && !InitBridgeJNI(env))
        {
            logger->Error("Cannot use overlays: Java bridge injection failed");
            env = NULL;
        }
    }
    ~SOverlayCall()
    {
        if(env && env->ExceptionCheck())
        {
            env->ExceptionDescribe();
            env->ExceptionClear();
        }
    }
};
static bool HasOverlay(int id)
{
    std::lock_guard<std::mutex> lock(g_OverlayMutex);
    return g_OverlayTexts.count(id) != 0;
}

int AML::AddOverlayText(const char* text, float x, float y, const DialogStyle* style)
{
    if(!text) text = "";
    SOverlayCall call;
    if(!call.env) return 0;

    jint styleData[14];
    std::string font;
    PackStyle(style, styleData, font);
    auto jText = MakeJNILocalRef(call.env, NewUTF8ByteArray(call.env, text));
    auto jStyle = MakeJNILocalRef(call.env, call.env->NewIntArray(14));
    if(jStyle.Get()) call.env->SetIntArrayRegion(jStyle.Get(), 0, 14, styleData);
    auto jFont = MakeJNILocalRef(call.env, NewUTF8ByteArray(call.env, font));
    if(!jText.Get() || !jStyle.Get() || !jFont.Get() || call.env->ExceptionCheck()) return 0;

    int id = ++g_nLastOverlayID;
    call.env->CallVoidMethod(g_OverlayObject, g_OverlayMethods.add, id, jText.Get(), x, y, jStyle.Get(), jFont.Get());
    if(call.env->ExceptionCheck()) return 0;

    std::lock_guard<std::mutex> lock(g_OverlayMutex);
    g_OverlayTexts[id] = text;
    return id;
}

void AML::SetOverlayText(int id, const char* text)
{
    if(!text) text = "";
    {
        std::lock_guard<std::mutex> lock(g_OverlayMutex);
        auto it = g_OverlayTexts.find(id);
        if(it == g_OverlayTexts.end() || it->second == text) return;
        it->second = text;
    }
    SOverlayCall call;
    if(!call.env) return;
    auto jText = MakeJNILocalRef(call.env, NewUTF8ByteArray(call.env, text));
    if(jText.Get()) call.env->CallVoidMethod(g_OverlayObject, g_OverlayMethods.setText, id, jText.Get());
}

void AML::SetOverlayPosition(int id, float x, float y)
{
    if(!HasOverlay(id)) return;
    SOverlayCall call;
    if(call.env) call.env->CallVoidMethod(g_OverlayObject, g_OverlayMethods.setPosition, id, x, y);
}

void AML::SetOverlayStyle(int id, const DialogStyle* style)
{
    if(!HasOverlay(id)) return;
    SOverlayCall call;
    if(!call.env) return;

    jint styleData[14];
    std::string font;
    PackStyle(style, styleData, font);
    auto jStyle = MakeJNILocalRef(call.env, call.env->NewIntArray(14));
    if(jStyle.Get()) call.env->SetIntArrayRegion(jStyle.Get(), 0, 14, styleData);
    auto jFont = MakeJNILocalRef(call.env, NewUTF8ByteArray(call.env, font));
    if(jStyle.Get() && jFont.Get() && !call.env->ExceptionCheck()) call.env->CallVoidMethod(g_OverlayObject, g_OverlayMethods.setStyle, id, jStyle.Get(), jFont.Get());
}

void AML::ShowOverlay(int id, int fadeMs, int slide, int holdMs)
{
    if(holdMs > 0) // It removes itself
    {
        std::lock_guard<std::mutex> lock(g_OverlayMutex);
        if(!g_OverlayTexts.erase(id)) return;
    }
    else if(!HasOverlay(id)) return;
    SOverlayCall call;
    if(call.env) call.env->CallVoidMethod(g_OverlayObject, g_OverlayMethods.show, id, (jint)fadeMs, (jint)slide, (jint)holdMs);
}

void AML::HideOverlay(int id, int fadeMs, int slide, bool remove)
{
    if(remove)
    {
        std::lock_guard<std::mutex> lock(g_OverlayMutex);
        if(!g_OverlayTexts.erase(id)) return;
    }
    else if(!HasOverlay(id)) return;
    SOverlayCall call;
    if(call.env) call.env->CallVoidMethod(g_OverlayObject, g_OverlayMethods.hide, id, (jint)fadeMs, (jint)slide, (jboolean)remove);
}

void AML::RemoveOverlay(int id)
{
    {
        std::lock_guard<std::mutex> lock(g_OverlayMutex);
        if(!g_OverlayTexts.erase(id)) return;
    }
    SOverlayCall call;
    if(call.env) call.env->CallVoidMethod(g_OverlayObject, g_OverlayMethods.remove, id);
}



static AML amlLocal;
IAML* aml = (IAML*)&amlLocal;
AML* g_pAML = &amlLocal;
