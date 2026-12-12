#pragma once

// Original WICS runtime bytes are external in every build.
// The VS project enables compatibility by default; direct compiler builds opt in.
// MSBuild: /p:EnableWicsComp=true, or compiler: /DWICS_ENABLE_WICSCOMP=1.
#ifndef WICS_ENABLE_WICSCOMP
#define WICS_ENABLE_WICSCOMP 0
#endif
