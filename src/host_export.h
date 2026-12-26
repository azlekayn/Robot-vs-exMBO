/* SPDX-License-Identifier: GPL-2.0-or-later */
/* EXMBO_HOST_EXPORT: a function of exmbo.exe the Windows network module looks up at run time
 * (gpu/bbnet/shadps4/shadnet/diag_bridge_win.cpp). Without the export the lookup fails silently and
 * the module uses its "off" answer. Only the file that defines the function sets EXMBO_HOST_BUILD, so
 * the module does not export its own bridge of the same name. */
#ifndef EXMBO_HOST_EXPORT_H
#define EXMBO_HOST_EXPORT_H
#if defined(_WIN32) && defined(EXMBO_HOST_BUILD)
#define EXMBO_HOST_EXPORT __declspec(dllexport)
#else
#define EXMBO_HOST_EXPORT
#endif
#endif
