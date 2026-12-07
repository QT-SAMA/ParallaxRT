#pragma once
#include "core/filter_config.h"
namespace parallaxrt {
inline bool uiEnglish(){return FilterConfigManager::instance().getConfig().language!=1;}
inline const wchar_t* uiText(const wchar_t* chinese,const wchar_t* english){return uiEnglish()?english:chinese;}
inline const char* uiText(const char* chinese,const char* english){return uiEnglish()?english:chinese;}
}
