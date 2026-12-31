/**********************************************************************

  Audacity: A Digital Audio Editor

  @file PathList.cpp

  Paul Licameli split from OldassityApp.cpp

**********************************************************************/

#include "PathList.h"

#include "FileNames.h"
#include "TempDirectory.h"
#include <wx/stdpaths.h>
#include <wx/utils.h>

#if HAVE_DLFCN_H && !defined(DISABLE_DLADDR)
#  if __linux__ && !defined(_GNU_SOURCE)
#    define _GNU_SOURCE
#  endif
#  include <dlfcn.h>
#  define HAVE_GET_LIBRARY_PATH 1
namespace
{
wxString GetLibraryPath()
{
   Dl_info info;
   // This is a GNU extension, but it's also supported on FreeBSD, OpenBSD, macOS and Solaris.
   if (dladdr(reinterpret_cast<const void*>(GetLibraryPath), &info))
      return info.dli_fname;
   return {};
}
}
#endif

void FileNames::InitializePathList()
{
   auto &standardPaths = wxStandardPaths::Get();
   const auto programPath = standardPaths.GetExecutablePath();

   //
   // Paths: set search path and temp dir path
   //
   FilePaths searchPaths;

#ifdef __WXGTK__
   const auto portablePrefix = wxPathOnly(wxPathOnly(programPath));

   // Make sure install prefix is set so wxStandardPath resolves paths properly
   if (wxDirExists(portablePrefix + L"/share/" wxT(OLDASSITY_NAME))) {
      // use prefix relative to executable location to make Oldassity portable
      standardPaths.SetInstallPrefix(portablePrefix);
   } else {
      // fallback to hard-coded prefix set during configuration
      standardPaths.SetInstallPrefix(wxT(INSTALL_PREFIX));
   }
   wxString installPrefix = standardPaths.GetInstallPrefix();

   /* Search path (for plug-ins, translations etc) is (in this order):
      * OLDASSITY_PATH followed by the legacy search path
      * The current directory
      * The user's "~/.audacity-data" or "Portable Settings" directory
      * The user's application-specific files directory
      * The "share" and "share/doc" directories in their install path */
   wxString home = wxGetHomeDir();

   wxString envTempDir = wxGetenv(wxT("TMPDIR"));
   if (!envTempDir.empty()) {
      /* On Unix systems, the environment variable TMPDIR may point to
         an unusual path when /tmp and /var/tmp are not desirable. */
      TempDirectory::SetDefaultTempDir( wxString::Format(
         wxT("%s/oldassity-%s"), envTempDir, wxGetUserId() ) );
   } else {
      /* On Unix systems, the default temp dir is in /var/tmp. */
      TempDirectory::SetDefaultTempDir( wxString::Format(
         wxT("/var/tmp/oldassity-%s"), wxGetUserId() ) );
   }

   const wxString appPath = wxGetenv(wxT("OLDASSITY_PATH"));
   if (!appPath.empty())
      FileNames::AddMultiPathsToPathList(appPath, searchPaths);

   // Continue to honor user-supplied search paths from older launchers.
#ifndef EXPERIMENTAL_DA
   wxString pathVar = wxGetenv(wxT("AUDACITY_PATH"));
#else
   wxString pathVar = wxGetenv(wxT("DARKAUDACITY_PATH"));
#endif
   if (!pathVar.empty())
      FileNames::AddMultiPathsToPathList(pathVar, searchPaths);
   FileNames::AddUniquePathToPathList(::wxGetCwd(), searchPaths);

   const auto progPath = wxPathOnly(programPath);

   FileNames::AddUniquePathToPathList(progPath, searchPaths);
   // Add the path to modules:
   FileNames::AddUniquePathToPathList(progPath + L"/lib/" wxT(OLDASSITY_NAME), searchPaths);

#if !defined(__WXMSW__)
   // On Unix systems, the common directory structure is
   // .../bin
   // .../lib
   const wxString progParentPath = wxPathOnly(progPath);

   if (!progParentPath.IsEmpty())
   {
      FileNames::AddUniquePathToPathList(progParentPath + L"/lib/" wxT(OLDASSITY_NAME), searchPaths);
      FileNames::AddUniquePathToPathList(progParentPath + L"/lib", searchPaths);
   }

#if HAVE_GET_LIBRARY_PATH
   const wxString thisLibPath = GetLibraryPath();
   if (!thisLibPath.IsEmpty())
      FileNames::AddUniquePathToPathList(wxPathOnly(thisLibPath), searchPaths);
#endif
#endif

   FileNames::AddUniquePathToPathList(FileNames::DataDir(), searchPaths);

#ifdef OLDASSITY_NAME
   FileNames::AddUniquePathToPathList(wxString::Format(wxT("%s/.%s-files"),
      home, wxT(OLDASSITY_NAME)),
      searchPaths);
   FileNames::AddUniquePathToPathList(FileNames::ModulesDir(),
      searchPaths);
   FileNames::AddUniquePathToPathList(wxString::Format(installPrefix + L"/share/%s", wxT(OLDASSITY_NAME)),
      searchPaths);
   FileNames::AddUniquePathToPathList(wxString::Format(installPrefix + L"/share/doc/%s", wxT(OLDASSITY_NAME)),
      searchPaths);
#else //OLDASSITY_NAME
   FileNames::AddUniquePathToPathList(wxString::Format(wxT("%s/.audacity-files"),
      home),
      searchPaths);
   FileNames::AddUniquePathToPathList(FileNames::ModulesDir(),
      searchPaths);
   FileNames::AddUniquePathToPathList(installPrefix + L"/share/audacity",
      searchPaths);
   FileNames::AddUniquePathToPathList(installPrefix + L"/share/doc/audacity",
      searchPaths);
#endif //OLDASSITY_NAME

   FileNames::AddUniquePathToPathList(installPrefix + L"/share/locale",
      searchPaths);

   FileNames::AddUniquePathToPathList(wxString::Format(wxT("./locale")),
      searchPaths);

#endif //__WXGTK__

// JKC Bug 1220: Use path based on home directory on WXMAC
#ifdef __WXMAC__
   wxFileName tmpFile;
   tmpFile.AssignHomeDir();
   wxString tmpDirLoc = tmpFile.GetPath(wxPATH_GET_VOLUME);
#else
   wxFileName tmpFile;
   tmpFile.AssignTempFileName(wxT("nn"));
   wxString tmpDirLoc = tmpFile.GetPath(wxPATH_GET_VOLUME);
   ::wxRemoveFile(tmpFile.GetFullPath());
#endif



   // On Mac and Windows systems, use the directory which contains Oldassity.
#ifdef __WXMSW__
   // On Windows, the path to the Oldassity program is programPath
   const auto progPath = wxPathOnly(programPath);
   FileNames::AddUniquePathToPathList(progPath, searchPaths);
   FileNames::AddUniquePathToPathList(progPath + wxT("\\Languages"), searchPaths);

   // See bug #1271 for explanation of location
   tmpDirLoc = FileNames::MkDir(wxStandardPaths::Get().GetUserLocalDataDir());
   TempDirectory::SetDefaultTempDir( wxString::Format(
      wxT("%s\\SessionData"), tmpDirLoc ) );
#endif //__WXWSW__

#ifdef __WXMAC__
   // On Mac OS X, the path to the Oldassity program is programPath
   const auto progPath = wxPathOnly(programPath);

   FileNames::AddUniquePathToPathList(progPath, searchPaths);
   // If Oldassity is a "bundle" package, then the root directory is
   // the great-great-grandparent of the directory containing the executable.
   //FileNames::AddUniquePathToPathList(progPath + wxT("/../../../"), searchPaths);

   // These allow for searching the "bundle"
   FileNames::AddUniquePathToPathList(
      progPath + wxT("/../"), searchPaths);
   FileNames::AddUniquePathToPathList(
      progPath + wxT("/../Resources"), searchPaths);

   // JKC Bug 1220: Using an actual temp directory for session data on Mac was
   // wrong because it would get cleared out on a reboot.
   TempDirectory::SetDefaultTempDir( wxString::Format(
      wxT("%s/Library/Application Support/Oldassity/SessionData"), tmpDirLoc) );

   //TempDirectory::SetDefaultTempDir( wxString::Format(
   //   wxT("%s/audacity-%s"),
   //   tmpDirLoc,
   //   wxGetUserId() ) );
#endif //__WXMAC__

   FileNames::SetAudacityPathList( std::move( searchPaths ) );
}
