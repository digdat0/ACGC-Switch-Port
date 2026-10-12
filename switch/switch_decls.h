/* switch_decls.h — forced into every TU of the Switch build (see CMakeLists.txt).
 * The Android declarations of bcmp/bcopy/bzero, plus <string.h>, which bionic pulls in
 * indirectly and some decomp headers (JUTFont.h) rely on. */
#ifndef AC_SWITCH_DECLS_H
#define AC_SWITCH_DECLS_H
#include <string.h>
#include "android_ansi_decls.h"
#endif
