/* MLS - Mod Loader`s Settings */
/* A functionality to store game/mods settings in a better way */
/* (for those who doesn`t like 1000 config files) */

#include <mod/amlmod.h>
#include <mod/logger.h>
#include <mod/listitem.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
#include <unistd.h>
#include "mls.h"

extern bool g_bMLSOnlyManualSaves;

struct MLSStorage
{
    char szKey[MAX_KEY_LEN];
    char szValue[MAX_VAL_LEN];
};

struct MLSKeychain;
MLSKeychain* listSets = NULL;
LIST_START(MLSKeychain)
    LIST_INITSTART(MLSKeychain)
        memset(&storage, 0, sizeof(storage));
    LIST_INITEND()

    static MLSKeychain* Find(const char* key)
    {
        if(!key || !key[0]) return NULL;
        LIST_FOR_FAST(listSets)
        {
            if(!strcmp(item->storage.szKey, key)) return item;
        }
        return NULL;
    }

    MLSStorage storage;
LIST_END()

void MLS::LoadFile()
{
    char path[512];
    snprintf(path, sizeof(path), "%s/gamesave.mls", aml->GetAndroidDataPath());

    FILE* f = fopen(path, "rb");
    if(!f)
    {
        if(errno != ENOENT) logger->Error("An error (%d - %s) opening MLS file!", errno, strerror(errno));
        return;
    }

    MLSStorage storage;
    while(fread(&storage, sizeof(MLSStorage), 1, f) == 1)
    {
        storage.szKey[MAX_KEY_LEN - 1] = 0;
        storage.szValue[MAX_VAL_LEN - 1] = 0;
        if(!storage.szKey[0]) continue;

        MLSKeychain* item = MLSKeychain::Find(storage.szKey);
        if(!item)
        {
            item = new MLSKeychain;
            item->Push(&listSets);
        }
        item->storage = storage;
    }

    if(ferror(f)) logger->Error("An error (%d - %s) reading MLS file!", errno, strerror(errno));
    else logger->Info("MLS file has been read. Sets: %d", listSets ? listSets->Count() : 0);
    fclose(f);
}

void MLS::SaveFile()
{
    char path[512], tmp[520];
    snprintf(path, sizeof(path), "%s/gamesave.mls", aml->GetAndroidDataPath());
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);

    FILE* f = fopen(tmp, "wb");
    if(!f) return;

    bool ok = true;
    LIST_FOR_REVERSE_FAST(listSets)
    {
        if(fwrite(&item->storage, sizeof(MLSStorage), 1, f) != 1) { ok = false; break; }
    }
    if(fclose(f) != 0) ok = false;
    if(!ok || rename(tmp, path) != 0) unlink(tmp);
}

bool MLS::HasValue(const char* key)
{
    return MLSKeychain::Find(key) != NULL;
}

void MLS::DeleteValue(const char* key)
{
    MLSKeychain* item = MLSKeychain::Find(key);
    if(!item) return;

    item->Remove(&listSets);
    delete item;
    if(!g_bMLSOnlyManualSaves) SaveFile();
}

void MLS::SetStr(const char* key, const char* val)
{
    if(!key || !key[0] || strnlen(key, MAX_KEY_LEN) >= MAX_KEY_LEN) return;

    char buf[MAX_VAL_LEN] = {};
    if(val) snprintf(buf, sizeof(buf), "%s", val);

    MLSKeychain* item = MLSKeychain::Find(key);
    if(item)
    {
        if(!strcmp(item->storage.szValue, buf)) return;
    }
    else
    {
        item = new MLSKeychain;
        snprintf(item->storage.szKey, sizeof(item->storage.szKey), "%s", key);
        item->Push(&listSets);
    }
    memcpy(item->storage.szValue, buf, sizeof(item->storage.szValue));
    if(!g_bMLSOnlyManualSaves) SaveFile();
}

void MLS::SetInt(const char* key, int32_t val)
{
    char buf[32];
    snprintf(buf, sizeof(buf), "%d", val);
    SetStr(key, buf);
}

void MLS::SetFloat(const char* key, float val)
{
    char buf[64];
    snprintf(buf, sizeof(buf), "%8.6f", val);
    SetStr(key, buf);
}

void MLS::SetInt64(const char* key, int64_t val)
{
    char buf[32];
    snprintf(buf, sizeof(buf), "%lld", (long long)val);
    SetStr(key, buf);
}

bool MLS::GetInt(const char* key, int32_t* val)
{
    if(!val) return false;
    MLSKeychain* item = MLSKeychain::Find(key);
    if(!item) return false;
    *val = atoi(item->storage.szValue);
    return true;
}

bool MLS::GetFloat(const char* key, float* val)
{
    if(!val) return false;
    MLSKeychain* item = MLSKeychain::Find(key);
    if(!item) return false;
    *val = (float)atof(item->storage.szValue);
    return true;
}

bool MLS::GetInt64(const char* key, int64_t* val)
{
    if(!val) return false;
    MLSKeychain* item = MLSKeychain::Find(key);
    if(!item) return false;
    *val = (int64_t)atoll(item->storage.szValue);
    return true;
}

bool MLS::GetStr(const char* key, char* val, size_t len)
{
    if(!val || !len) return false;
    MLSKeychain* item = MLSKeychain::Find(key);
    if(!item) return false;
    snprintf(val, len, "%s", item->storage.szValue);
    return true;
}
