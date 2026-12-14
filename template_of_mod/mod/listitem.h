#ifndef __LISTITEM_H
#define __LISTITEM_H

#include <stddef.h> // use of undeclared identifier 'NULL'

#define LIST_START(__cls_name) struct __cls_name { \
    __cls_name *pPrev; \
    __cls_name *pNext; \
    __cls_name *pLast; \
    unsigned int nCount; \
    typedef __cls_name MyClass; \
    \
    inline unsigned int Count() { __cls_name *self = this; __asm__("" : "+r"(self)); return !self ? 0 : self->First()->nCount; } \
    inline __cls_name *First() \
    { \
        __cls_name *first = this; \
        __asm__("" : "+r"(first)); \
        if(!first) return NULL; \
        if(first->pPrev == first) { first->pPrev = NULL; return first; } \
        while(first->pPrev != NULL) first = first->pPrev; \
        return first; \
    } \
    inline __cls_name *CalcLast() \
    { \
        __cls_name *last = this; \
        __asm__("" : "+r"(last)); \
        if(!last) return NULL; \
        while(last->pNext != NULL) last = last->pNext; \
        return last; \
    } \
    inline __cls_name *Last() \
    { \
        return pLast; \
    } \
    inline void Push(__cls_name **listPtr) \
    { \
        if(!listPtr) return; \
        __cls_name*& list = *listPtr; \
        pPrev = NULL; \
        if(list == NULL) { \
            pNext = NULL; \
            pLast = this; \
            nCount = 1; \
        } else { \
            pNext = list; \
            pLast = list->pLast; \
            list->pPrev = this; \
            nCount = list->nCount + 1; \
        } \
        list = this; \
    } \
    inline bool Remove(__cls_name **listPtr) { \
        if(!listPtr || !*listPtr || !pLast) return false; \
        __cls_name*& list = *listPtr; \
        if(list == this) { \
            if(pNext) { \
                list = pNext; \
                list->nCount = nCount - 1; \
                list->pPrev = NULL; \
                list->pLast = pLast; \
            } else { \
                list = NULL; \
            } \
        } \
        else if(!pPrev) { \
            return false; \
        } \
        else if(list->pLast == this) { \
            list->pLast = pPrev; \
            pPrev->pNext = NULL; \
            --(list->nCount); \
        } else { \
            pPrev->pNext = pNext; \
            if(pNext) pNext->pPrev = pPrev; \
            --(list->nCount); \
        } \
        pNext = NULL; pPrev = NULL; pLast = NULL; \
        return true; \
    } \
    inline bool InList(__cls_name **listPtr) \
    { \
        if(!listPtr) return false; \
        LIST_FOR_FAST(*listPtr) { \
            if(item == this) return true; \
        } \
        return false; \
    }

#define LIST_END() \
};

#define LIST_INITSTART(__cls_name) \
    __cls_name() {

#define LIST_INITEND() \
        pPrev = NULL; \
        pNext = NULL; \
        pLast = NULL; \
        nCount = 1; \
    }

// Never use FAST versions if you do "Remove" or "Push" in a loop! Or maintain it by yourself!

#define LIST_FOR(__list) for(auto item = __list, itemNext = item ? item->pNext : NULL; item != NULL; item = itemNext, itemNext = item ? item->pNext : NULL)
#define LIST_FOR_FAST(__list) for(auto item = __list; item != NULL; item = item->pNext)
#define LIST_FOR2(__list, __itemname) for(auto __itemname = __list, itemNext = __itemname ? __itemname->pNext : NULL; __itemname != NULL; __itemname = itemNext, itemNext = __itemname ? __itemname->pNext : NULL)
#define LIST_FOR2_FAST(__list, __itemname) for(auto __itemname = __list; __itemname != NULL; __itemname = __itemname->pNext)
#define LIST_FOR_REVERSE(__list) for(auto item = __list ? __list->pLast : NULL, itemPrev = item ? item->pPrev : NULL; item != NULL; item = itemPrev, itemPrev = item ? item->pPrev : NULL)
#define LIST_FOR_REVERSE_FAST(__list) for(auto item = __list ? __list->pLast : NULL; item != NULL; item = item->pPrev)
#define LIST_RESET(__list, __resetFunc) LIST_FOR(__list) { __resetFunc(); item->Remove(&__list); }

#endif // __LISTITEM_H