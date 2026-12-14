#include <modslist.h>
#include <modpaks.h>
#include <unistd.h>
#include <mod/logger.h>
#include <mod/listitem.h>

extern ModDesc* pLastModProcessed;
extern int g_nFailedToLoad;
extern thread_local int g_nLatestDownloadErrorCode;

Mods* listMods = NULL;
LIST_START(Mods)

    LIST_INITSTART(Mods)
        pModInfo = NULL;
        pModDesc = NULL;
        pHandle = NULL;
    LIST_INITEND()

    static void AddNew(ModInfo* info, void* libhandle, const char* path)
    {
        Mods* newItem = new Mods;
        newItem->pModInfo = info;
        newItem->pHandle = libhandle;

        ModDesc* d = new ModDesc();
        d->m_pInfo = info;
        d->m_pHandle = libhandle;
        d->m_aDependencies = NULL;
        if(path) snprintf(d->m_szLibPath, sizeof(d->m_szLibPath), "%s", path);
        else d->m_szLibPath[0] = 0;
        if(libhandle != NULL)
        {
            GetDependenciesListFn getDepList = (GetDependenciesListFn)dlsym(libhandle, "__GetDepsList");
            if(getDepList != NULL) d->m_aDependencies = getDepList();
        }
        newItem->pModDesc = d;

        newItem->Push(&listMods);
    }
    static Mods* Get(const char* guid)
    {
        if(!guid || !guid[0]) return NULL;
        LIST_FOR_FAST(listMods)
        {
            if(!strcmp(item->pModInfo->szGUID, guid)) return item;
        }
        return NULL;
    }
    static void Delete(Mods* item)
    {
        void* handle = item->pHandle;
        if(pLastModProcessed == item->pModDesc) pLastModProcessed = NULL;
        if(item->Remove(&listMods))
        {
            delete item->pModDesc;
            delete item;
            if(handle) dlclose(handle);
        }
    }
    int CompareVersion(const char* szVersion)
    {
        const ModVersion& v = pModInfo->version;
        unsigned short major = 0, minor = 0, revision = 0, build = 0;
        sscanf(szVersion, "%hu.%hu.%hu.%hu", &major, &minor, &revision, &build);

        if(v.major != major) return (v.major > major) ? 1 : -1;
        if(v.minor != minor) return (v.minor > minor) ? 1 : -1;
        if(v.revision != revision) return (v.revision > revision) ? 1 : -1;
        if(v.build != build) return (v.build > build) ? 1 : -1;
        return 0;
    }

    ModInfo* pModInfo;
    ModDesc* pModDesc;
    void* pHandle;
LIST_END()

bool ModsList::AddMod(ModInfo* modInfo, void* modhandle, const char* path)
{
    if(modInfo == NULL || modInfo->szGUID[0] == 0) return false;
    if(Mods::Get(modInfo->szGUID) != NULL) return false;
    Mods::AddNew(modInfo, modhandle, path);
    return true;
}

bool ModsList::RemoveMod(ModInfo* modInfo)
{
    if(!modInfo) return false;
    LIST_FOR(listMods)
    {
        if(item->pModInfo == modInfo)
        {
            Mods::Delete(item);
            return true;
        }
    }
    return false;
}

bool ModsList::RemoveMod(const char* szGUID)
{
    Mods* item = Mods::Get(szGUID);
    if(!item) return false;
    Mods::Delete(item);
    return true;
}

bool ModsList::HasMod(const char* szGUID)
{
    return (Mods::Get(szGUID) != NULL);
}

bool ModsList::HasModOfVersion(const char* szGUID, const char* szVersion)
{
    Mods* item = Mods::Get(szGUID);
    if(!item) return false;
    if(!szVersion || !szVersion[0]) return true;
    return (item->CompareVersion(szVersion) >= 0);
}

bool ModsList::HasModOfBiggerVersion(const char* szGUID, const char* szVersion)
{
    Mods* item = Mods::Get(szGUID);
    if(!item) return false;
    if(!szVersion || !szVersion[0]) return true;
    return (item->CompareVersion(szVersion) > 0);
}

void ModsList::ProcessDependencies()
{
    bool removed;
    do
    {
        removed = false;
        LIST_FOR(listMods)
        {
            ModInfoDependency* depList = item->pModDesc->m_aDependencies;
            if(!depList) continue;

            ModInfo* info = item->pModInfo;
            for(int i = 0; depList[i].szGUID && depList[i].szGUID[0] != 0; ++i)
            {
                if(depList[i].szVersion && depList[i].szVersion[0] != 0)
                {
                    if(!HasModOfVersion(depList[i].szGUID, depList[i].szVersion))
                    {
                        logger->Error("Mod (GUID %s) requires a mod %s of version %s and newer", info->szGUID, depList[i].szGUID, depList[i].szVersion);
                        Mods::Delete(item);
                        ++g_nFailedToLoad;
                        removed = true;
                        break;
                    }
                }
                else
                {
                    if(!HasMod(depList[i].szGUID))
                    {
                        logger->Error("Mod (GUID %s) requires a mod %s of any version", info->szGUID, depList[i].szGUID);
                        Mods::Delete(item);
                        ++g_nFailedToLoad;
                        removed = true;
                        break;
                    }
                }
            }
        }
    }
    while(removed);

    LIST_FOR_FAST(listMods)
    {
        item->pModDesc->m_aDependencies = NULL;
    }
}

void ModsList::ProcessPreLoading()
{
    LIST_FOR_FAST(listMods)
    {
        void* handle = item->pHandle;
        if(handle != NULL)
        {
            ModDesc* desc = item->pModDesc;
            pLastModProcessed = desc;

            OnModLoadFn onModPreLoadFn = (OnModLoadFn)dlsym(handle, "OnModPreLoad");
            if(onModPreLoadFn != NULL) onModPreLoadFn();

            desc->m_fnOnModLoaded = (OnModLoadFn)dlsym(handle, "OnModLoad");
            desc->m_fnOnModUnloaded = (OnModLoadFn)dlsym(handle, "OnModUnload");
            desc->m_fnRequestUpdaterURL = (GetUpdaterURLFn)dlsym(handle, "OnUpdaterURLRequested");
            desc->m_fnInterfaceAddedCB = (OnInterfaceAddedFn)dlsym(handle, "OnInterfaceAdded");
            desc->m_fnOnAllModsLoaded = (OnModLoadFn)dlsym(handle, "OnAllModsLoaded");
            desc->m_fnGameCrashedCB = (OnGameCrashedFn)dlsym(handle, "OnGameCrash");
        }
    }
    logger->Info("Mods were preloaded!");
}

void ModsList::ProcessLoading()
{
    LIST_FOR_FAST(listMods)
    {
        ModDesc* desc = item->pModDesc;
        if(desc->m_fnOnModLoaded)
        {
            pLastModProcessed = desc;
            desc->m_fnOnModLoaded();
        }
    }
    logger->Info("Mods were loaded!");
}

void ModsList::ProcessUnloading()
{
    LIST_FOR_FAST(listMods)
    {
        ModDesc* desc = item->pModDesc;
        if(desc->m_fnOnModUnloaded)
        {
            pLastModProcessed = desc;
            desc->m_fnOnModUnloaded();
        }
    }
}

void ModsList::ProcessUpdater()
{
    LIST_FOR_FAST(listMods)
    {
        ModDesc* desc = item->pModDesc; // No pLastModProcessed, this runs beside the loading
        if(desc->m_fnRequestUpdaterURL)
        {
            const char* url = desc->m_fnRequestUpdaterURL();
            if(!url || !url[0]) continue;
            if(DownloadFileToData(url))
            {
                ProcessData(desc);
            }
            else
            {
                logger->Error("Updater failed to determine an update info for %s, err %d", desc->m_pInfo->GUID(), g_nLatestDownloadErrorCode);
            }
        }
    }
}

void ModsList::ProcessCrash(const char* szLibName, int sig, int code, uintptr_t libaddr, mcontext_t* mcontext)
{
    LIST_FOR_FAST(listMods)
    {
        ModDesc* desc = item->pModDesc;
        if(desc->m_fnGameCrashedCB)
        {
            pLastModProcessed = desc;
            desc->m_fnGameCrashedCB(szLibName, sig, code, libaddr, mcontext);
        }
    }
}

int ModsList::GetModsNum()
{
    return listMods ? listMods->Count() : 0;
}

static char signalbuf[2048];
#define fd_printf(format, ...) \
    do { int _macro_len = snprintf(signalbuf, sizeof(signalbuf), format, ##__VA_ARGS__); \
        if(_macro_len > 0) { \
            if((size_t)_macro_len >= sizeof(signalbuf)) _macro_len = (int)(sizeof(signalbuf) - 1); \
            write(g_nLogFileFd, signalbuf, (size_t)_macro_len); \
        } } while(0)
void ModsList::PrintModsList(int g_nLogFileFd)
{
    if(g_nLogFileFd < 0) return;

    fd_printf("\n----------------------------------------------------\nList of loaded mods (count=%d):\n", GetModsNum());

    LIST_FOR_REVERSE_FAST(listMods)
    {
        ModInfo* info = item->pModInfo;
        ModDesc* desc = item->pModDesc;

        fd_printf("%s (%s, version %s)\n", info->Name(), info->Author(), info->VersionString());
        fd_printf(" - GUID: %s | Base: " PTRFMT " | Path: %s\n", info->GUID(), (uintptr_t)desc->m_pHandle, desc->m_szLibPath);
    }
}

void ModsList::OnInterfaceAdded(const char* name, const void* ptr)
{
    ModDesc* prevMod = pLastModProcessed;
    LIST_FOR_FAST(listMods)
    {
        ModDesc* desc = item->pModDesc;
        if(desc->m_fnInterfaceAddedCB)
        {
            pLastModProcessed = desc;
            desc->m_fnInterfaceAddedCB(name, ptr);
        }
    }
    pLastModProcessed = prevMod;
}

void ModsList::OnAllModsLoaded()
{
    LIST_FOR_FAST(listMods)
    {
        ModDesc* desc = item->pModDesc;
        if(desc->m_fnOnAllModsLoaded)
        {
            pLastModProcessed = desc;
            desc->m_fnOnAllModsLoaded();
        }
    }
    logger->Info("Mods were postloaded!");
}

void ModsList::ListMods(_ListModsCallback cb, void* data, bool startWithLatest)
{
    if(!cb) return;

    char szGUID[sizeof(ModInfo::szGUID)], szVersion[sizeof(ModInfo::szVersion)];
    if(startWithLatest)
    {
        // Start from the latest mod
        LIST_FOR_FAST(listMods)
        {
            ModInfo* info = item->pModInfo;
            strxcpy(szGUID, info->GUID(), sizeof(szGUID)); szGUID[sizeof(szGUID) - 1] = '\0';
            strxcpy(szVersion, info->VersionString(), sizeof(szVersion)); szVersion[sizeof(szVersion) - 1] = '\0';
            cb(szGUID, szVersion, data);
        }
    }
    else
    {
        // Start from AMLCore
        LIST_FOR_REVERSE_FAST(listMods)
        {
            ModInfo* info = item->pModInfo;
            strxcpy(szGUID, info->GUID(), sizeof(szGUID)); szGUID[sizeof(szGUID) - 1] = '\0';
            strxcpy(szVersion, info->VersionString(), sizeof(szVersion)); szVersion[sizeof(szVersion) - 1] = '\0';
            cb(szGUID, szVersion, data);
        }
    }
}

static ModsList modlistLocal;
ModsList* modlist = &modlistLocal;
