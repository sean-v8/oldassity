/**********************************************************************

  Audacity: A Digital Audio Editor

  ModuleConstants.cpp

  Paul Licameli

**********************************************************************/

#include "ModuleConstants.h"

// Historical wx application and vendor key. Changing this can move user data.
// The visible application name is set separately during startup.
const std::wstring AppName =
#ifndef EXPERIMENTAL_DA
   L"Audacity"
#else
   L"DarkAudacity"
#endif
;
