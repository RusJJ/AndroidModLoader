#ifndef DONT_USE_STB
    #include <mod/thirdparty/stb_sprintf.h>
    #define sprintf stbsp_sprintf
    #define snprintf stbsp_snprintf
#endif
#include <string>
#include <unordered_map>
#include <vector>
#include <string_view>
#include <unistd.h>
#include <dirent.h>
#include <sys/stat.h> // mkdir
#include <sys/sendfile.h> // sendfile
#include <sys/system_properties.h> // __system_property_get
#include <fcntl.h> // "open" flags
#include <android/looper.h> // ALooper
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <mutex>
#include <thread>
#include <limits.h>

#include <aml.h>
#include <defines.h>
#include <modpaks.h>
#include <mls.h>
#include <mod/amlmod.h>
#include <mod/logger.h>
#include <mod/config.h>

#include <jnifn.h>

#ifdef __IL2CPPUTILS
    #include <il2cpp/functions.h>
#endif

// Should be after config.h in main.cpp
#include <icfg_desc.h>
#include <iaudio_desc.h>
// Should be after config.h in main.cpp

#include <interfaces.h>
#include <modslist.h>

#ifndef AML_PATH_MAX
    #ifdef PATH_MAX
        #define AML_PATH_MAX PATH_MAX
    #else
        #define AML_PATH_MAX 4096
    #endif
#endif

#define MOD_FILE_MODE (S_IRUSR | S_IWUSR | S_IXUSR | S_IRGRP | S_IWGRP | S_IXGRP)

pid_t g_MainThreadID = 0;
bool g_bShowUpdatedToast, g_bShowUpdateFailedToast, g_bEnableFileDownloads;
bool g_bCrashAML = false, g_bNoMods = false, g_bSimplerCrashLog = false, g_bNoSPInLog = false,
     g_bNoModsInLog = false, g_bMLSOnlyManualSaves = false, g_bDumpAllThreads = true,
     g_bMoreRegsInfo = true, g_bDumpThreadRegisters = true, g_bDumpJHookSystemData = false;
int g_nEnableNews, g_nDownloadTimeout;
int g_nAndroidSDKVersion = 0, g_nFailedToLoad = 0;
thread_local int g_nLatestDownloadErrorCode = 0;
ConfigEntry* g_pLastNewsId = NULL;
char g_szInternalStoragePath[256]{0},
     g_szAppName[256]{0},
     g_szFakeAppName[256]{0},
     g_szNativeLibPath[512]{0},
     g_szModsDir[256]{0},
     g_szInternalModsDir[256]{0},
     g_szAndroidDataRootDir[256]{0},
     g_szAndroidDataDir[256]{0},
     g_szCfgPath[256]{0},
     g_szFastman92Android[256]{0},
     g_szDataDirPath[256]{0};
const char* g_szDataDir = g_szDataDirPath;
char g_szUserAgent[256]{0};

jobject appContext = NULL;
JNIEnv* g_env = NULL;
std::unordered_map<std::string, jobject> g_InjectedInstances;

// Main
static ModInfo modinfoLocal("net.rusjj.aml", "AML Core", "1.5.0", "RusJJ aka [-=KILL MAN=-]");
ModInfo* amlmodinfo = &modinfoLocal;

static Config cfgLocal("ModLoaderCore"); Config* cfg = &cfgLocal;
static CFG icfgLocal;                    ICFG* icfg = &icfgLocal;
static Audio iaudioLocal;                IAudio* iaudio = &iaudioLocal;

inline size_t __strlen(const char *str)
{
    const char* s = str;
    while(*s) ++s;
    return (s - str);
}

inline bool __ispathdel(char s)
{
    return (s == '\\' || s == '/');
}

inline void __pathback(char *str)
{
    const char* s = str;
    uint16_t i = 0;
    while(*s) ++s;
    while(s != str)
    {
        if(!__ispathdel(*(--s))) break;
    }
    while(s != str)
    {
        if(__ispathdel(*(--s)))
        {
            i = (uint16_t)(s - str);
        }
        else if(i != 0) break;
    }
    if(i > 0) str[i] = 0;
}

inline bool EndsWith(const char* base, const char* str)
{
    size_t blen = strlen(base), slen = strlen(str);
    return (blen >= slen) && (!strcmp(base + blen - slen, str));
}

inline bool EndsWithSO(const char* base)
{
    size_t blen = strlen(base);
    return (blen >= 3) && (!strcmp(base + blen - 3, ".so"));
}

inline bool RemoveTempFile(const char* path)
{
    if(unlink(path) == 0 || errno == ENOENT) return true;
    if(errno == EACCES || errno == EPERM)
    {
        chmod(path, MOD_FILE_MODE); // XMDS
        if(unlink(path) == 0 || errno == ENOENT) return true;
    }
    return false;
}

inline int OpenDestFile(const char* dest, mode_t mode)
{
    int outFd = open(dest, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode);
    if(outFd < 0 && (errno == EACCES || errno == EPERM))
    {
        chmod(dest, MOD_FILE_MODE);
        unlink(dest);
        outFd = open(dest, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode);
    }
    return outFd;
}

// Is this actually faster, bruh?
// P.S. Yeah, it is!
inline bool CopyFileFaster(const char* file, const char* dest, bool execMode = false)
{
    int inFd = open(file, O_RDONLY | O_CLOEXEC);
    if(inFd < 0) return false;
    struct stat statBuf;
    if(fstat(inFd, &statBuf) != 0)
    {
        close(inFd);
        return false;
    }
    int outFd = OpenDestFile(dest, execMode ? MOD_FILE_MODE : statBuf.st_mode);
    if(outFd < 0)
    {
        close(inFd);
        return false;
    }
    if(execMode) fchmod(outFd, MOD_FILE_MODE);

    off_t bytesLeft = statBuf.st_size;
    unsigned char errors = 0;
    while(bytesLeft > 0)
    {
        size_t chunk = (bytesLeft > (off_t)0x7FFF0000) ? (size_t)0x7FFF0000 : (size_t)bytesLeft;
        ssize_t bytesCopied = sendfile(outFd, inFd, NULL, chunk);
        if(bytesCopied > 0) bytesLeft -= bytesCopied;
        else if(bytesCopied == 0) break;
        else
        {
            ++errors;
            if(errors < 5 && (errno == EINTR || errno == EAGAIN)) continue;
            break; // Unrecoverable error here.
        }
    }

    int closeErr = close(outFd);
    close(inFd);
    if(bytesLeft > 0 || closeErr != 0)
    {
        unlink(dest);
        return false;
    }
    return true;
}
// Buffered fallback version
inline bool CopyFile(const char* file, const char* dest, bool execMode = false)
{
    int inFd = open(file, O_RDONLY | O_CLOEXEC);
    if(inFd < 0) return false;
    struct stat statBuf;
    mode_t mode = (execMode || fstat(inFd, &statBuf) != 0) ? MOD_FILE_MODE : statBuf.st_mode;
    int outFd = OpenDestFile(dest, mode);
    if(outFd < 0)
    {
        close(inFd);
        return false;
    }
    if(execMode) fchmod(outFd, MOD_FILE_MODE);

    char copyBuf[65536];
    bool success = true;
    for(;;)
    {
        ssize_t nRead = read(inFd, copyBuf, sizeof(copyBuf));
        if(nRead == 0) break;
        if(nRead < 0)
        {
            if(errno == EINTR) continue;
            success = false;
            break;
        }
        ssize_t written = 0;
        while(written < nRead)
        {
            ssize_t nWritten = write(outFd, copyBuf + written, (size_t)(nRead - written));
            if(nWritten > 0) written += nWritten;
            else if(nWritten < 0 && (errno == EINTR || errno == EAGAIN)) continue;
            else
            {
                success = false;
                break;
            }
        }
        if(!success) break;
    }

    int closeErr = close(outFd);
    close(inFd);
    if(!success || closeErr != 0)
    {
        unlink(dest);
        return false;
    }
    return true;
}

bool AML_CopyFile(const char* file, const char* dest)
{
    return (CopyFileFaster(file, dest) || CopyFile(file, dest));
}

inline bool HasFakeAppName()
{
    return (g_szFakeAppName[0] != 0 && strlen(g_szFakeAppName) > 5);
}

static bool CopyJStringUTF(JNIEnv* env, jstring str, char* out, size_t outLen, bool lowercase = false)
{
    if(!env || !str || !out || outLen == 0) return false;

    const char* tmp = env->GetStringUTFChars(str, NULL);
    if(!tmp)
    {
        if(env->ExceptionCheck()) env->ExceptionClear();
        return false;
    }

    size_t i = 0;
    if(lowercase)
    {
        for(; tmp[i] != 0 && i < outLen - 1; ++i)
        {
            out[i] = (char)tolower((unsigned char)tmp[i]);
        }
        out[i] = 0;
    }
    else
    {
        snprintf(out, outLen, "%s", tmp);
    }

    env->ReleaseStringUTFChars(str, tmp);
    return true;
}

typedef const char* (*SpecificGameFn)();
void LoadMods(const char* path)
{
    ModInfo* pModInfo = NULL;
    SpecificGameFn maybeINeedAGame = NULL;
    GetModInfoFn modInfoFn = NULL;

    char buf[AML_PATH_MAX], dataBuf[AML_PATH_MAX];
    DIR* dir = opendir(path);
    if(dir != NULL)
    {
        logger->Info("Loading mods from %s", path);
        struct dirent *diread; void* handle;
        const char* gameName = HasFakeAppName() ? g_szFakeAppName : g_szAppName;
        while((diread = readdir(dir)) != NULL)
        {
            if(diread->d_name[0] == '.' && (diread->d_name[1] == '.' || diread->d_name[1] == 0)) continue; // Skip . and ..
#ifdef DT_DIR
            if(diread->d_type == DT_DIR) continue;
#endif
            if(!EndsWithSO(diread->d_name))
            {
                // Useless info for us
                //logger->Error("File %s is not a mod, atleast it is NOT .SO file!", diread->d_name);
                continue;
            }

            int srcLen = snprintf(buf, sizeof(buf), "%s/%s", path, diread->d_name);
            int tmpLen = snprintf(dataBuf, sizeof(dataBuf), "%s/%s", g_szDataDir, diread->d_name);
            if(srcLen < 0 || srcLen >= (int)sizeof(buf) || tmpLen < 0 || tmpLen >= (int)sizeof(dataBuf))
            {
                logger->Error("Skipping mod %s: path is too long", diread->d_name);
                continue;
            }

            if(!CopyFileFaster(buf, dataBuf, true) && !CopyFile(buf, dataBuf, true))
            {
                logger->Error("File %s is failed to be copied! :(", diread->d_name);
                continue;
            }

            handle = dlopen(dataBuf, RTLD_NOW); // Load it to the RAM
            if(!handle)
            {
                logger->Error("Failed to load mod %s: %s", diread->d_name, dlerror());
                RemoveTempFile(dataBuf);
                continue;
            }
            
            bool keepLoaded = false;
            modInfoFn = (GetModInfoFn)dlsym(handle, "__GetModInfo");
            if(modInfoFn != NULL)
            {
                pModInfo = modInfoFn();
                if(pModInfo == NULL)
                {
                    logger->Error("Mod %s returned NULL from __GetModInfo!", diread->d_name);
                }
                else
                {
                    maybeINeedAGame = (SpecificGameFn)dlsym(handle, "__INeedASpecificGame");
                    const char* requiredGame = maybeINeedAGame ? maybeINeedAGame() : NULL;
                    if(requiredGame != NULL && requiredGame[0] != 0 && strcmp(requiredGame, gameName) != 0)
                    {
                        logger->Error("Mod (GUID %s) built for the game %s!", pModInfo->GUID(), requiredGame);
                    }
                    else if(!modlist->AddMod(pModInfo, handle, buf))
                    {
                        logger->Error("Mod (GUID %s) is already loaded!", pModInfo->GUID());
                    }
                    else
                    {
                        logger->Info("Mod (GUID %s) has been pre-processed.", pModInfo->GUID());
                        keepLoaded = true;
                    }
                }
            }
            if(!keepLoaded)
            {
                dlclose(handle);
            }
            if(!RemoveTempFile(dataBuf))
            {
                logger->Error("Failed to remove temp mod file! This might break the mod loading. Error %d", errno);
            }
        }
        closedir(dir);
    }
    else
    {
        logger->Error("Failed to load mods: unable to open directory");
    }
}

extern ModDesc* pLastModProcessed;

void StartSignalHandler();
void HookALog();
JavaVM *g_pJavaVM = NULL;
void *g_pJavaReserved = NULL;

extern bool bAndroidLog_OnlyImportant, bAndroidLog_NoAfter, bAML_HasFastmanModified;
bool g_bAMLStarted = false;

pthread_key_t g_JNIThreadKey;
static pthread_once_t g_JNIKeyOnce = PTHREAD_ONCE_INIT;
static void DetachJNIOnThreadExit(void* env)
{
    if(env && g_pJavaVM) g_pJavaVM->DetachCurrentThread();
}
static void CreateJNIThreadKey()
{
    pthread_key_create(&g_JNIThreadKey, DetachJNIOnThreadExit);
}
JNIEnv* GetCurrentJNI()
{
    pthread_once(&g_JNIKeyOnce, CreateJNIThreadKey);
    
    JNIEnv* env = (JNIEnv*)pthread_getspecific(g_JNIThreadKey);
    if(env) return env;

    if(g_pJavaVM)
    {
        if(g_pJavaVM->GetEnv((void**)&env, JNI_VERSION_1_6) == JNI_OK && env) return env;
        if(g_pJavaVM->AttachCurrentThread(&env, NULL) == 0 && env)
        {
            pthread_setspecific(g_JNIThreadKey, env);
            return env;
        }
    }
    return NULL;
}

// https://stackoverflow.com/questions/46869901/how-to-get-the-android-context-instance-when-calling-jni-method
jobject g_GlobalContext = NULL;
static std::mutex g_ContextMutex;
jobject GetCurrentContext()
{
    std::lock_guard<std::mutex> lock(g_ContextMutex);
    if(g_GlobalContext) return g_GlobalContext;

    JNIEnv* env = GetCurrentJNI();
    if(!env) return NULL;

    jclass activityThread = env->FindClass("android/app/ActivityThread");
    if(!activityThread) { if(env->ExceptionCheck()) env->ExceptionClear(); return NULL; }
    jmethodID currentActivityThread = env->GetStaticMethodID(activityThread, "currentActivityThread", "()Landroid/app/ActivityThread;");
    if(!currentActivityThread) { if(env->ExceptionCheck()) env->ExceptionClear(); env->DeleteLocalRef(activityThread); return NULL; }
    jobject activityThreadObj = env->CallStaticObjectMethod(activityThread, currentActivityThread);
    if(env->ExceptionCheck()) { env->ExceptionClear(); activityThreadObj = NULL; }
    if(!activityThreadObj) { env->DeleteLocalRef(activityThread); return NULL; }
    jmethodID getApplication = env->GetMethodID(activityThread, "getApplication", "()Landroid/app/Application;");
    if(!getApplication) { if(env->ExceptionCheck()) env->ExceptionClear(); env->DeleteLocalRef(activityThreadObj); env->DeleteLocalRef(activityThread); return NULL; }

    jobject localContext = env->CallObjectMethod(activityThreadObj, getApplication);
    if(env->ExceptionCheck()) { env->ExceptionClear(); localContext = NULL; }
    if(localContext)
    {
        g_GlobalContext = env->NewGlobalRef(localContext);
        env->DeleteLocalRef(localContext);
    }
    env->DeleteLocalRef(activityThreadObj);
    env->DeleteLocalRef(activityThread);
    return g_GlobalContext;
}

jobject g_GlobalActivity = NULL;
static std::mutex g_ActivityMutex;
jobject GetCurrentActivity()
{
    std::lock_guard<std::mutex> lock(g_ActivityMutex);
    if(g_GlobalActivity) return g_GlobalActivity;

    JNIEnv* env = GetCurrentJNI();
    if(!env) return NULL;

    jclass activityThreadClass = env->FindClass("android/app/ActivityThread");
    if(!activityThreadClass) { if(env->ExceptionCheck()) env->ExceptionClear(); return NULL; }
    jmethodID currentActivityThreadMethod = env->GetStaticMethodID(activityThreadClass, "currentActivityThread", "()Landroid/app/ActivityThread;");
    if(!currentActivityThreadMethod)
    {
        if(env->ExceptionCheck()) env->ExceptionClear();
        env->DeleteLocalRef(activityThreadClass);
        return NULL;
    }
    jobject activityThreadObj = env->CallStaticObjectMethod(activityThreadClass, currentActivityThreadMethod);
    if(env->ExceptionCheck()) { env->ExceptionClear(); activityThreadObj = NULL; }
    if(!activityThreadObj)
    {
        env->DeleteLocalRef(activityThreadClass);
        return NULL;
    }
    
    jfieldID mActivitiesField = env->GetFieldID(activityThreadClass, "mActivities", "Landroid/util/ArrayMap;");
    if(!mActivitiesField)
    {
        if(env->ExceptionCheck()) env->ExceptionClear();
        env->DeleteLocalRef(activityThreadObj);
        env->DeleteLocalRef(activityThreadClass);
        return NULL;
    }
    
    jobject mActivities = env->GetObjectField(activityThreadObj, mActivitiesField);
    if(env->ExceptionCheck()) { env->ExceptionClear(); mActivities = NULL; }
    if(!mActivities)
    {
        env->DeleteLocalRef(activityThreadObj);
        env->DeleteLocalRef(activityThreadClass);
        return NULL;
    }

    jclass arrayMapClass = env->GetObjectClass(mActivities);
    jmethodID isEmptyMethod = env->GetMethodID(arrayMapClass, "isEmpty", "()Z");
    if(!isEmptyMethod)
    {
        if(env->ExceptionCheck()) env->ExceptionClear();
        env->DeleteLocalRef(arrayMapClass);
        env->DeleteLocalRef(mActivities);
        env->DeleteLocalRef(activityThreadObj);
        env->DeleteLocalRef(activityThreadClass);
        return NULL;
    }
    
    jboolean isEmpty = env->CallBooleanMethod(mActivities, isEmptyMethod);
    if(env->ExceptionCheck()) { env->ExceptionClear(); isEmpty = JNI_TRUE; }
    if(isEmpty)
    {
        env->DeleteLocalRef(arrayMapClass);
        env->DeleteLocalRef(mActivities);
        env->DeleteLocalRef(activityThreadObj);
        env->DeleteLocalRef(activityThreadClass);
        return NULL;
    }

    jmethodID valueAtMethod = env->GetMethodID(arrayMapClass, "valueAt", "(I)Ljava/lang/Object;");
    if(!valueAtMethod)
    {
        if(env->ExceptionCheck()) env->ExceptionClear();
        env->DeleteLocalRef(arrayMapClass);
        env->DeleteLocalRef(mActivities);
        env->DeleteLocalRef(activityThreadObj);
        env->DeleteLocalRef(activityThreadClass);
        return NULL;
    }
    jobject activityClientRecord = env->CallObjectMethod(mActivities, valueAtMethod, 0);
    if(env->ExceptionCheck()) { env->ExceptionClear(); activityClientRecord = NULL; }
    if(!activityClientRecord)
    {
        env->DeleteLocalRef(arrayMapClass);
        env->DeleteLocalRef(mActivities);
        env->DeleteLocalRef(activityThreadObj);
        env->DeleteLocalRef(activityThreadClass);
        return NULL;
    }

    jclass acrClass = env->GetObjectClass(activityClientRecord);
    jfieldID activityField = env->GetFieldID(acrClass, "activity", "Landroid/app/Activity;");
    if(activityField)
    {
        jobject localActivity = env->GetObjectField(activityClientRecord, activityField);
        if(env->ExceptionCheck()) { env->ExceptionClear(); localActivity = NULL; }
        if(localActivity)
        {
            g_GlobalActivity = env->NewGlobalRef(localActivity);
            env->DeleteLocalRef(localActivity);
        }
    }
    else if(env->ExceptionCheck())
    {
        env->ExceptionClear();
    }

    env->DeleteLocalRef(arrayMapClass);
    env->DeleteLocalRef(mActivities);
    env->DeleteLocalRef(activityClientRecord);
    env->DeleteLocalRef(acrClass);
    env->DeleteLocalRef(activityThreadObj);
    env->DeleteLocalRef(activityThreadClass);

    return g_GlobalActivity;
}

AAssetManager* g_AssetManager = NULL;
AAssetManager* GetCurrentAssetManager()
{
    if(g_AssetManager) return g_AssetManager;

    JNIEnv* env = GetCurrentJNI();
    if(!env) return NULL;
    
    return ( g_AssetManager = GetAssetManager(env) );
}

std::vector<void*> g_vLibrariesToBeLoaded;
template <typename Func> void AML_SplitText(const char* txt, Func action)
{
    if(!txt) return;

    std::string_view text(txt);
    size_t start = 0;
    size_t end = text.find(',');

    while(end != std::string_view::npos)
    {
        action(text.substr(start, end - start));
        
        start = end + 1;
        end = text.find(',', start);
    }

    if(start < text.size()) action(text.substr(start));
}
void AML_InitLibs(const char* libsArray)
{
    g_vLibrariesToBeLoaded.clear();
    if(!libsArray || !libsArray[0]) return; // Nothing to load.
    
    AML_SplitText(libsArray, [](std::string_view item)
    {
        std::string lib(item);
        if(lib.size() < 4 || ( lib[0] != 'l' || lib[1] != 'i' || lib[2] != 'b') )
        {
            lib = "lib" + lib + ".so";
        }
        void* libHandle = dlopen(lib.c_str(), RTLD_NOW);
        if(libHandle) g_vLibrariesToBeLoaded.push_back(libHandle);
    });
}
void AML_PostLoadLibs()
{
    for(void* libHandle : g_vLibrariesToBeLoaded)
    {
        auto libEntry = (void(*)(JavaVM*, void*))dlsym(libHandle, "JNI_OnLoad");
        if(libEntry) libEntry(g_pJavaVM, g_pJavaReserved);
    }
}

static char g_szNewsString[512]{0};
static std::mutex g_NewsMutex;

void CopyNewsString(char* buf, size_t len)
{
    std::lock_guard<std::mutex> lock(g_NewsMutex);
    strxcpy(buf, g_szNewsString, len);
}

static void LoadNewsAndUpdate(bool bEnableUpdater)
{
    if(g_nEnableNews > 0)
    {
        char news[sizeof(g_szNewsString)]{0};
        if(aml->DownloadFileToData("https://raw.githubusercontent.com/RusJJ/AndroidModLoader/main/news.txt", news, sizeof(news)) && news[0])
        {
            {
                std::lock_guard<std::mutex> lock(g_NewsMutex);
                strxcpy(g_szNewsString, news, sizeof(g_szNewsString));
            }

            char newsBuf[24]{0};
            memcpy(newsBuf, news, 16);
            if(g_pLastNewsId && strncmp(g_pLastNewsId->GetString(), newsBuf, 16) != 0)
            {
                for(int i = 0; i < g_nEnableNews; ++i)
                {
                    aml->ShowToast(true, "%s", news);
                }

                newsBuf[16] = '|'; // Anti- news spamming :p
                newsBuf[17] = 0;
                g_pLastNewsId->SetString(newsBuf);
                cfg->Save();
            }
        }
    }
    if(g_pLastNewsId)
    {
        delete g_pLastNewsId;
        g_pLastNewsId = NULL;
    }
    if(bEnableUpdater)
    {
        modlist->ProcessUpdater();
        logger->Info("Mods were updated!");
    }
}

bool PushToJavaUIThread(void (*fn)(void*), void* data);
// Bottom left: how many mods are loaded. Bottom right, in red: how many failed
static void ShowModsLoadedOverlay(void*)
{
    char text[128];
    DialogStyle style;
    style.background = 0xB0000000;
    style.cornerRadius = 8.0f;
    style.textSize = 12.0f;

    int loaded = modlist->GetModsNum() - 1; // Not counting AML itself
    snprintf(text, sizeof(text), "AML v%s: %d mod%s loaded", amlmodinfo->VersionString(), loaded, (loaded == 1) ? "" : "s");
    aml->ShowOverlay(aml->AddOverlayText(text, 0.0f, 1.0f, &style), 400, OVERLAY_SLIDE_LEFT, 8000);

    if(g_nFailedToLoad > 0)
    {
        style.text = 0xFFFF5050;
        snprintf(text, sizeof(text), "%d mod%s failed to load", g_nFailedToLoad, (g_nFailedToLoad == 1) ? "" : "s");
        aml->ShowOverlay(aml->AddOverlayText(text, 1.0f, 1.0f, &style), 400, OVERLAY_SLIDE_RIGHT, 10000);
    }
}

void StartAMLRightNow(const char* libsArray = NULL)
{
    if(g_bAMLStarted)
    {
        logger->Error("Something was trying to boot-up AML again.");
        return;
    }

    logger->SetTag("AndroidModLoader");
    jstring jTmp;

    /* JNI Environment */
    if (g_pJavaVM->GetEnv(reinterpret_cast<void**>(&g_env), JNI_VERSION_1_6) != JNI_OK)
    {
        logger->Error("Cannot get JNI Environment!");
        return;
    }

    /* Application Context */
    jobject localContext = ::GetGlobalContext(g_env);
    if(localContext == NULL)
    {
        logger->Error("Failed to resolve Android application context.");
        return;
    }
    appContext = g_env->NewGlobalRef(localContext);
    g_env->DeleteLocalRef(localContext);
    if(appContext == NULL)
    {
        logger->Error("AML Library should be loaded in \"onCreate\" or by injecting it directly into the main game library!");
        return;
    }

    #ifdef AML32
        snprintf(g_szUserAgent, sizeof(g_szUserAgent), "AndroidModLoader/v%s (Android; ARM; ARM32)", amlmodinfo->VersionString());
    #else
        snprintf(g_szUserAgent, sizeof(g_szUserAgent), "AndroidModLoader/v%s (Android; ARM; ARM64)", amlmodinfo->VersionString());
    #endif

    // Preload libs
    AML_InitLibs(libsArray);
    
    /* Must Have for mods */
    modlist->AddMod(amlmodinfo, 0, "localpath (core)");
    interfaces->Register(AML_INTERFACE_STR, aml);
    interfaces->Register(CFG_INTERFACE_STR, icfg);
    interfaces->Register(AUDIO_INTERFACE_STR, iaudio);

    /* Permissions! We really need them for configs! */
    /*if(!HasPermissionGranted(g_env, appContext, "READ_EXTERNAL_STORAGE") ||
       !HasPermissionGranted(g_env, appContext, "WRITE_EXTERNAL_STORAGE"))
    {
        // Instead of appContext should be !!!ACTIVITY!!! <- Hard to get without SMALI-Inject (just a smali hand-rewritten, lol)
        RequestPermissions(g_env, appContext);
    }*/

    /* Internal Storage */
    jobject storageDir = GetStorageDir(g_env);
    jTmp = GetAbsolutePath(g_env, storageDir);
    if(!CopyJStringUTF(g_env, jTmp, g_szInternalStoragePath, sizeof(g_szInternalStoragePath)))
    {
        logger->Error("Failed to determine internal storage path.");
        if(jTmp) g_env->DeleteLocalRef(jTmp);
        if(storageDir) g_env->DeleteLocalRef(storageDir);
        return;
    }
    if(jTmp) g_env->DeleteLocalRef(jTmp);
    if(storageDir) g_env->DeleteLocalRef(storageDir);

    /* Package Name */
    jTmp = GetPackageName(g_env, appContext);
    if(!CopyJStringUTF(g_env, jTmp, g_szAppName, sizeof(g_szAppName), true))
    {
        logger->Error("Failed to determine package name.");
        if(jTmp) g_env->DeleteLocalRef(jTmp);
        return;
    }
    if(jTmp) g_env->DeleteLocalRef(jTmp);
    logger->Info("Determined app info: %s", g_szAppName);

  #ifdef FASTMAN92_CODE
    /* Fastman92 Part */
    bAML_HasFastmanModified = GetExternalFilesDir_FLA(g_env, appContext, g_szFastman92Android, sizeof(g_szFastman92Android));
    __pathback(g_szFastman92Android);

    // Android/data/... dir
    snprintf(g_szAndroidDataRootDir, sizeof(g_szAndroidDataRootDir), "%s/", g_szFastman92Android);
    
    // Android/data/.../mods dir
    snprintf(g_szModsDir, sizeof(g_szModsDir), "%s/mods/", g_szFastman92Android);
    mkdir(g_szModsDir, 0777);

    // Android/data/.../files dir
    snprintf(g_szAndroidDataDir, sizeof(g_szAndroidDataDir), "%s/files/", g_szFastman92Android);
    mkdir(g_szAndroidDataDir, 0777);
    
    // Android/data/.../configs dir
    snprintf(g_szCfgPath, sizeof(g_szCfgPath), "%s/configs/", g_szFastman92Android);
    mkdir(g_szCfgPath, 0777);
  #else
    /* Create a folder in /Android/data/.../ */
    snprintf(g_szAndroidDataRootDir, sizeof(g_szAndroidDataRootDir), "%s/Android/data/%s/", g_szInternalStoragePath, g_szAppName);
    DIR* dir = opendir(g_szAndroidDataRootDir);
    if(dir != NULL) closedir(dir);
    else GetExternalFilesDir(g_env, appContext);

    /* Create "mods" folder in /Android/data/.../ */
    snprintf(g_szModsDir, sizeof(g_szModsDir), "%s/Android/data/%s/mods/", g_szInternalStoragePath, g_szAppName);
    mkdir(g_szModsDir, 0777);

    /* Create "files" folder in /Android/data/.../ */
    snprintf(g_szAndroidDataDir, sizeof(g_szAndroidDataDir), "%s/Android/data/%s/files/", g_szInternalStoragePath, g_szAppName);
    mkdir(g_szAndroidDataDir, 0777); // Who knows, right?

    /* Create "configs" folder in /Android/data/.../ */
    snprintf(g_szCfgPath, sizeof(g_szCfgPath), "%s/Android/data/%s/configs/", g_szInternalStoragePath, g_szAppName);
    mkdir(g_szCfgPath, 0777);
  #endif

    /* root/data/data Folder */
    jobject filesDir = GetFilesDir(g_env, appContext);
    jstring filesPath = GetAbsolutePath(g_env, filesDir);
    if(!CopyJStringUTF(g_env, filesPath, g_szDataDirPath, sizeof(g_szDataDirPath)))
    {
        logger->Error("Failed to determine app data path.");
        if(filesPath) g_env->DeleteLocalRef(filesPath);
        if(filesDir) g_env->DeleteLocalRef(filesDir);
        return;
    }
    if(filesPath) g_env->DeleteLocalRef(filesPath);
    if(filesDir) g_env->DeleteLocalRef(filesDir);

    /* AML Config */
    logger->Info("Reading core config...");
    cfg->Init(); // That's why we dont have it in config.cpp
    cfg->Bind("Author", "")->SetString("RusJJ aka [-=KILL MAN=-]"); cfg->ClearLast();
    cfg->Bind("Discord", "")->SetString("https://discord.gg/2MY7W39kBg"); cfg->ClearLast();
    bool bHasChangedCfgAuthor = cfg->IsValueChanged();
    cfg->Bind("Version", "")->SetString(amlmodinfo->VersionString()); cfg->ClearLast();
    cfg->Bind("LaunchedTimeStamp", 0)->SetInt((int)time(NULL)); cfg->ClearLast();
    cfg->Bind("FakePackageName", "")->GetString(g_szFakeAppName, sizeof(g_szFakeAppName)); cfg->ClearLast();
    snprintf(g_szInternalModsDir, sizeof(g_szInternalModsDir), "%s/%s/%s", g_szInternalStoragePath, cfg->Bind("InternalModsFolder", "AMLMods")->GetString(), g_szAppName); cfg->ClearLast();
    bool internalModsPriority = cfg->GetBool("InternalModsFirst", true);
    logger->ToggleOutput(cfg->GetBool("EnableLogcats", true));
    bool bEnableUpdater = cfg->GetBool("EnableUpdater", true);
    g_bShowUpdatedToast = cfg->GetBool("ShowUpdaterToast", true);
    g_bShowUpdateFailedToast = cfg->GetBool("ShowUpdaterFailedToast", true);
    g_bEnableFileDownloads = cfg->GetBool("EnableModFileDownloads", true);
    g_nEnableNews = clampint(0, 3, cfg->GetInt("ShowNewsForFewTimes", 3));
    g_pLastNewsId = cfg->Bind("LastNewsIdShowed", 0, "Savings");
    g_nDownloadTimeout = clampint(1, 5, cfg->GetInt("DownloadTimeout", 2));
    bool bShowModsOverlay = cfg->GetBool("ShowModsLoadedOverlay", true);

    g_bCrashAML = cfg->GetBool("CrashAML", false, "DevTools");
    g_bNoMods = cfg->GetBool("DontLoadMods", false, "DevTools");
    //g_bSimplerCrashLog = cfg->GetBool("SimplerCrashLogs", g_bSimplerCrashLog, "DevTools");
    g_bNoSPInLog = cfg->GetBool("NoStackInCrashLog", false, "DevTools");
    g_bNoModsInLog = cfg->GetBool("NoModsInCrashLog", false, "DevTools");
    g_bMLSOnlyManualSaves = cfg->GetBool("MLSOnlyManualSaves", false, "DevTools");
    g_bDumpAllThreads = cfg->GetBool("CrashLogFromAllThreads", true, "DevTools");
    g_bDumpThreadRegisters = cfg->GetBool("CrashLogThreadRegisters", true, "DevTools");
    g_bMoreRegsInfo = cfg->GetBool("MoreRegistersInfo", true, "DevTools");
    g_bDumpJHookSystemData = cfg->GetBool("DumpJHookSystemData", false, "DevTools");

    cfg->Save();

    /* Android version */
    char sdk_ver_str[92]; // PROPERTY_VALUE_MAX
    if(__system_property_get("ro.build.version.sdk", sdk_ver_str))
    {
        g_nAndroidSDKVersion = atoi(sdk_ver_str);
    }
    else if(g_nAndroidSDKVersion == 0)
    {
        if(__system_property_get("ro.build.version.release", sdk_ver_str))
        {
            g_nAndroidSDKVersion = atoi(sdk_ver_str);
        }
        else
        {
            jclass versionClass = g_env->FindClass("android/os/Build$VERSION");
            if(versionClass)
            {
                jfieldID sdkIntFieldID = g_env->GetStaticFieldID(versionClass, "SDK_INT", "I");
                if(sdkIntFieldID) g_nAndroidSDKVersion = g_env->GetStaticIntField(versionClass, sdkIntFieldID);
                if(g_env->ExceptionCheck()) g_env->ExceptionClear();
                g_env->DeleteLocalRef(versionClass);
            }
            else if(g_env->ExceptionCheck())
            {
                g_env->ExceptionClear();
            }
        }
    }

    /* Catch the fish! */
    if(cfg->GetBool("SignalHandler", true))
    {
        g_pAML->AddFeature("SIGNAL");
        StartSignalHandler();
    }

    /* Catch another fish! */
    bAndroidLog_OnlyImportant = !cfg->GetBool("PrintLogsToFile_Verbose", false);
    bAndroidLog_NoAfter = cfg->GetBool("PrintLogsToFile_NoLogCat", false);
    if(cfg->GetBool("PrintLogsToFile", false))
    {
        g_pAML->AddFeature("LOGHOOK");
        HookALog();
    }

    /* Mods? */
    logger->Info("Working with mods...");
    #ifdef __IL2CPPUTILS
        logger->Info("IL2CPP: Attempting to initialize IL2CPP-Utils");
        IL2CPP::Func::HookFunctions();
    #endif
    if(!g_bNoMods)
    {
        MLS::LoadFile();
        if(g_szInternalModsDir[0] != 0)
        {
            LoadMods(internalModsPriority ? g_szInternalModsDir : g_szModsDir);
            LoadMods(internalModsPriority ? g_szModsDir : g_szInternalModsDir);
        }
        else
        {
            LoadMods(g_szModsDir);
        }
    }

    /* All mods are loaded now. We should check for dependencies! */
    logger->Info("Checking for dependencies...");
    modlist->ProcessDependencies();
    
    /* Process features */
    #ifdef __XDL
        g_pAML->AddFeature("XDL");
    #endif
    #ifdef __IL2CPPUTILS
        g_pAML->AddFeature("IL2CPP");
    #endif
    if(g_pAML->IsGameFaked()) g_pAML->AddFeature("FAKEGAME");
    if(bHasChangedCfgAuthor) g_pAML->AddFeature("STEALER"); // For fun
    if(!logger->HasOutput()) g_pAML->AddFeature("NOLOGGING");
    
    if(bEnableUpdater) g_pAML->AddFeature("UPDATER");
    
    /* All mods are sorted and should be loaded! */
    if(!g_bNoMods)
    {
        modlist->ProcessPreLoading();
        modlist->ProcessLoading();
        modlist->OnAllModsLoaded();
        logger->Info("Mods were launched!");
        if(bShowModsOverlay && !PushToJavaUIThread(ShowModsLoadedOverlay, NULL)) ShowModsLoadedOverlay(NULL);
    }
    pLastModProcessed = NULL;

    /* Fake crash for crash handler testing (does not work?) */
    //if(g_bCrashAML) __builtin_trap(); // Dont let really weird guys to use this...

    // Final initialisation (mods can now modify JNI_OnLoad! )
    AML_PostLoadLibs();

    g_bAMLStarted = true;

    // The updater needs the callbacks registered during mod startup.
    if(g_nEnableNews > 0 || (bEnableUpdater && !g_bNoMods))
    {
        std::thread(LoadNewsAndUpdate, bEnableUpdater && !g_bNoMods).detach();
    }
    else if(g_pLastNewsId)
    {
        delete g_pLastNewsId;
        g_pLastNewsId = NULL;
    }
}



extern "C" JNIEXPORT void JNICALL Java_net_rusjj_amlcore_launchAMLCore(JNIEnv *env, jclass clazz, jstring libsArray)
{
    // Early stage. Launches required libraries, JNI_OnLoad is delayed.
    const char* szLibsArray = (libsArray ? env->GetStringUTFChars(libsArray, NULL) : NULL);

    StartAMLRightNow(szLibsArray);

    if(szLibsArray) env->ReleaseStringUTFChars(libsArray, szLibsArray);
}

static int g_nJavaUIPipe = -1;
struct JavaUIThreadTask { void (*fn)(void*); void* data; };
static int JavaUIThreadLoop(int fd, int events, void* data)
{
    if(events & (ALOOPER_EVENT_ERROR | ALOOPER_EVENT_HANGUP))
    {
        close(fd);
        return 0;
    }

    JavaUIThreadTask task;
    for(int i = 0; i < 32; ++i)
    {
        ssize_t result;
        do
        {
            result = read(fd, &task, sizeof(task));
        }
        while(result < 0 && errno == EINTR);

        if(result == (ssize_t)sizeof(task))
        {
            if(task.fn != NULL) task.fn(task.data);
        }
        else if(result == 0)
        {
            close(fd);
            return 0;
        }
        else
        {
            break;
        }
    }
    return 1;
}
static void InitJavaUIThreadLooper()
{
    ALooper* looper = ALooper_forThread();
    int pipes[2];
    if(!looper || pipe2(pipes, O_NONBLOCK | O_CLOEXEC) != 0) return;

    if(ALooper_addFd(looper, pipes[0], ALOOPER_POLL_CALLBACK, ALOOPER_EVENT_INPUT, JavaUIThreadLoop, NULL) != 1)
    {
        close(pipes[0]);
        close(pipes[1]);
        return;
    }

    ALooper_acquire(looper);
    g_nJavaUIPipe = pipes[1];
}
bool PushToJavaUIThread(void (*fn)(void*), void* data)
{
    if(g_nJavaUIPipe < 0 || !fn) return false;

    JavaUIThreadTask task = { fn, data };
    ssize_t result;
    do
    {
        result = write(g_nJavaUIPipe, &task, sizeof(task));
    }
    while(result < 0 && errno == EINTR);

    return result == (ssize_t)sizeof(task);
}
JNIEXPORT jint JNI_OnLoad(JavaVM *vm, void *reserved)
{
    g_pJavaVM = vm;
    g_pJavaReserved = reserved;

    // Some important stuff to do first
    g_MainThreadID = gettid();
    InitJavaUIThreadLooper();
    
    /* For the delayed start-up (later) */
    StartAMLRightNow(); // Temporarily do it just like before!
    
    /* Return the value it needs */
    return JNI_VERSION_1_6;
}

void ClearIniPointers();
JNIEXPORT void JNI_OnUnload(JavaVM* vm, void* reserved)
{
    // Not sure if it'll work...
    // It worked once in my tests, lol
    // UPD: It is NOT safe. Android moment.

    modlist->ProcessUnloading();
    ClearIniPointers();
}
