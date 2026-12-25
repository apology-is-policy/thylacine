#pragma once
#include "cmakeconfig.h"
#include <wtf/Platform.h>
#ifdef __cplusplus
#undef new
#undef delete
#include <wtf/FastMalloc.h>
#include <wtf/ExportMacros.h>
#include <wtf/TZoneMalloc.h>
#include <JavaScriptCore/JSExportMacros.h>
#include <WebCore/PlatformExportMacros.h>
#include <pal/ExportMacros.h>
#endif
