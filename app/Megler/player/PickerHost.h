// The phone's own picker of files and its camera, for what a Java app asks of Android's documents UI, photo picker and camera
// app (megler_system_host.pick, core/include/megler.h; the framework's megler.Pickers): Windows' FileOpenPicker and
// CameraCaptureUI, shown on the UI thread. What the user picked or took is copied into the request's folder (one of the
// app's data, which the core names) and the core is answered (megler_pick_done) from a thread of the shell's: the names of
// the copies, the user backing out, or Windows failing. The thunk returns at once: false while a picker or the camera is up
// already (Windows refuses a second), and then the app hears the user backed out.
//
//   FileOpenPicker   its filter from the request's MIME types (filterFor: "image/*" the pictures' extensions, a type whose
//                    kind is not known "*"), opening in the pictures, videos or music library for an app that takes those
//                    (with thumbnails) and in the documents otherwise; one file, or several (PickMultipleFilesAsync: Windows
//                    has no limit, the first `max` are taken). Windows 10 Mobile's picker takes the whole screen and hides
//                    the app's window meanwhile (the session pauses the app: player/Session.cpp), a PC's is a window of its own.
//   CameraCaptureUI  Windows' camera, for a photo (JPEG) or a video (MP4, at most `duration_s`, low definition for quality 0):
//                    Windows 10 Mobile's since 1511 (it ignores the crop it never offers), and a PC's with a camera. The
//                    file it leaves in the app's TempState is copied as IMG_<date>_<time>.jpg / VID_<date>_<time>.mp4, as
//                    Android's camera names them, and deleted.
//
//   FolderPicker     for a folder (MEGLER_PICK_FOLDER, Android's ACTION_OPEN_DOCUMENT_TREE), opening in the library the app's
//                    EXTRA_INITIAL_URI points into: the folder's path in the app's shared storage is the answer, /sdcard
//                    having the phone's folders linked into it (megler_storage_host: StorageHost) -- a folder in one of the
//                    links, or one of them, is "<link>/<path>" (pathInStorage). Nothing is copied: the app works in the
//                    folder through Android's external storage provider (megler.ExternalStorage). A folder in none of
//                    the links is added as one (StorageHost::add: Windows remembers it for Megler, FutureAccessList), which
//                    apps have from their next start, and this request is answered as Windows failing.
//
// The log says what was asked and what came back: the types, how many files and their extensions -- never their names, nor
// a folder's.
//
// For a run no one picks in (an auto run, a test on the phone), flag files in LocalState\flags answer the next request in place
// of the user, nothing shown; only their names are read, and each is removed once used:
//   pick-cancel        the next request is answered as the user backing out;
//   pick-file-<name>   the next request is answered with the file <name> in the Pictures library's folder Megler (where
//                      packages are copied to the phone: Phone\Pictures\Megler over USB), as if the user had picked it or
//                      the camera had taken it -- copied into the request's folder like any picked file. A request for
//                      several takes every such flag there is (sorted by name, at most its `max`), one for one file the
//                      first. A name the folder does not have is answered as Windows failing.
//   pick-folder-<path> the next request for a folder is answered with <path> in the app's shared storage, '~' standing for
//                      '/' ("pick-folder-Documents~Notes": /sdcard/Documents/Notes), as if the user had picked it.
// (tools/phone-flags.py set pick-file-photo.jpg; then the app's "attach" or "take a photo".)
#pragma once

#include "megler.h"
#include "PickerFilter.h"

#include <functional>
#include <string>
#include <vector>

namespace megler::app::pickerHost {

/// UI thread, once (systemHost::attach): the window the pickers are shown over.
void attach(winrt::Windows::UI::Core::CoreDispatcher dispatcher);
/// megler_system_host.pick.
bool MEGLER_CB thunk(void* user, const megler_pick_request* request);

/// The flags' answer to a request (see above), the flags it used removed: `found` false when there is none.
struct FlagAnswer {
    bool found = false, cancel = false;
    std::vector<std::wstring> names;
};
FlagAnswer takeFlags(const std::wstring& flagsFolder, bool multiple, int max);

/// The files `names` of `source` (a folder's path) copied into `folder` and the core answered for request `id`: MEGLER_PICK_OK
/// with the copies' names, or MEGLER_PICK_FAILED when one is not there or could not be copied. Off the UI thread; what
/// megler_pick_done was given is returned too.
struct Answer {
    int status = MEGLER_PICK_FAILED;
    std::vector<std::string> names;
};
Answer answerFromFolder(unsigned id, const std::wstring& source, const std::vector<std::wstring>& names, const std::wstring& folder);

/// For the tests: where pick-file-<name> flags take their files from, in place of the Pictures library's Megler folder.
void setFlagSource(const std::wstring& folder);

/// A folder of the phone's that the apps' shared storage has as /sdcard/<name> (a link of megler_storage_host): its name
/// there and Windows' path of it.
struct LinkedFolder {
    std::string name;
    std::wstring path;
};
/// UI thread, once (systemHost::attach): the links a picked folder is found among (StorageHost::links), and how a folder in
/// none of them is added as one for the apps' next start (StorageHost::add on the UI thread: the name it got, or empty).
void setStorage(std::function<std::vector<LinkedFolder>()> links, std::function<std::string(winrt::Windows::Storage::StorageFolder const&)> add);
/// UI thread, once (systemHost::attach): what is done, off the UI thread, when a folder picked for the running app was added
/// for its next start and the request is to be answered as failed (issue #118) -- the user told so, `answer` called (the
/// request answered; at most once, and anyway once this returns), and the app maybe restarted. Kept out of this file, which
/// the shell's tests build alone (mg_shell_tests): the question and the restart are systemHost's and session's.
void setFolderAdded(std::function<void(std::function<void()> answer)> added);
/// The path under /sdcard of Windows' folder `path`: "<link>" for a link's own folder, "<link>/<parts>" for one within it
/// (letters compared without their case, '\' made '/'); empty when it is in none of `links`.
std::string pathInStorage(const std::wstring& path, const std::vector<LinkedFolder>& links);
/// The flags' answer to a folder's request: the path of pick-folder-<path> ('~' for '/'), or "-" for pick-cancel, the flag
/// removed; empty when there is none.
std::string takeFolderFlag(const std::wstring& flagsFolder);

} // namespace megler::app::pickerHost
