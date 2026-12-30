/*
 * qjs_api.h -- the KIMIX_QJS_API linkage macro family (kimix-qjs).
 *
 * Same three states as KIMIX_SCRIPT_API / KIMIX_LLM_API (src/core/dll_export.h):
 *
 *   KIMIX_QJS_STATIC      -> nothing (a static build/archive: the target
 *                            kimix-qjs is static and defines this publicly, so
 *                            both the library and its consumers see plain
 *                            declarations).
 *   KIMIX_QJS_EXPORT_DLL  -> dllexport / default visibility (reserved for a
 *                            future shared variant).
 *   neither (default)     -> dllimport on Windows, nothing elsewhere.
 */
#pragma once
#ifndef KIMIX_QJS_API_H
#define KIMIX_QJS_API_H

#include <core/dll_export.h>

#if defined(KIMIX_QJS_STATIC)
    #define KIMIX_QJS_API
#elif defined(KIMIX_QJS_EXPORT_DLL)
    #ifdef _WIN32
        #define KIMIX_QJS_API __declspec(dllexport)
    #else
        #define KIMIX_QJS_API __attribute__((visibility("default")))
    #endif
#else
    #ifdef _WIN32
        #define KIMIX_QJS_API __declspec(dllimport)
    #else
        #define KIMIX_QJS_API
    #endif
#endif

#endif /* KIMIX_QJS_API_H */
