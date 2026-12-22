#include <windows.h>
#include <strsafe.h>
#include <string>
#include <vector>
#include <thread>
#include <chrono>
#include <atomic>
#include <shlobj.h>

#pragma comment(lib, "User32.lib")
#pragma comment(lib, "Shell32.lib")
#pragma comment(lib, "Advapi32.lib")
#pragma comment(lib, "Ole32.lib")

#define DOPUS_PLUGIN_HELPER
#include "headers/vfs plugins.h"
#include "headers/plugin support.h"
#include "RcloneClient.h"
#include "Utils.h"

std::atomic<bool> g_PluginUnloading(false);
std::atomic<int> g_ActiveThreads(0);

static const GUID GUIDPlugin_Rclone = 
{ 0x8A1B2C3D, 0x4E5F, 0x6A7B, { 0x8C, 0x9D, 0x0E, 0x1F, 0x2A, 0x3B, 0x4C, 0x5D } };

struct RCLONE_VFS_DATA {
    HWND hwndMsgWindow;
};

struct VFS_FILE_CONTEXT {
    bool isWrite;
    std::wstring targetFs;
    std::wstring targetRemote;

    HINTERNET hHttpRequest;
    bool writeFailed;

    HANDLE hReadPipe;
    HANDLE hProcess;
    uint64_t seekPos;
    uint64_t streamPos;
    uint64_t fileSize;

    VFS_FILE_CONTEXT() : isWrite(false), hHttpRequest(NULL), writeFailed(false), hReadPipe(NULL), hProcess(NULL), seekPos(0), streamPos(0), fileSize(0) {}

    ~VFS_FILE_CONTEXT() {
        if (hHttpRequest) WinHttpCloseHandle(hHttpRequest);
        if (hReadPipe) CloseHandle(hReadPipe);
        if (hProcess) { TerminateProcess(hProcess, 0); CloseHandle(hProcess); }
    }

    bool StartStreamProcess() {
        if (hProcess) {
            TerminateProcess(hProcess, 0);
            CloseHandle(hProcess);
            CloseHandle(hReadPipe);
            hProcess = NULL;
            hReadPipe = NULL;
        }

        SECURITY_ATTRIBUTES saAttr = {sizeof(SECURITY_ATTRIBUTES), NULL, TRUE};
        HANDLE hPipeWrite = NULL;
        if (!CreatePipe(&hReadPipe, &hPipeWrite, &saAttr, 0)) return false;
        
        SetHandleInformation(hReadPipe, HANDLE_FLAG_INHERIT, 0); 

        STARTUPINFOW si = {sizeof(si)};
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
        si.wShowWindow = SW_HIDE;
        si.hStdOutput = hPipeWrite; 
        si.hStdError = GetStdHandle(STD_ERROR_HANDLE); 

        std::wstring exe = RcloneClient::GetRcloneExePath();
        std::wstring cmd = L"\"" + exe + L"\" cat --offset " + std::to_wstring(seekPos) + L" \"" + targetFs + targetRemote + L"\"";
        std::vector<wchar_t> cmdBuf(cmd.begin(), cmd.end());
        cmdBuf.push_back(L'\0');

        PROCESS_INFORMATION pi = {0};
        BOOL res = CreateProcessW(NULL, cmdBuf.data(), NULL, NULL, TRUE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi);
        
        CloseHandle(hPipeWrite);

        if (res) {
            hProcess = pi.hProcess;
            CloseHandle(pi.hThread);
            streamPos = seekPos;
            return true;
        } else {
            CloseHandle(hReadPipe);
            hReadPipe = NULL;
            return false;
        }
    }
};

void NormalizePath(std::wstring& path) {
    for (auto& c : path) { if (c == L'\\') c = L'/'; }
    while (path.length() > 9 && path[9] == L'/') {
        path.erase(9, 1);
    }
    size_t pos;
    while ((pos = path.find(L"//", 9)) != std::wstring::npos) {
        path.erase(pos, 1);
    }
    while (path.length() > 9 && path.back() == L'/') path.pop_back();
}

bool WriteHttpChunk(HINTERNET hRequest, const void* data, DWORD size) {
    char chunkHeader[32];
    sprintf_s(chunkHeader, "%X\r\n", size);
    DWORD bytesWritten = 0;

    if (!WinHttpWriteData(hRequest, chunkHeader, (DWORD)strlen(chunkHeader), &bytesWritten)) return false;
    if (size > 0 && !WinHttpWriteData(hRequest, const_cast<void*>(data), size, &bytesWritten)) return false;
    if (!WinHttpWriteData(hRequest, "\r\n", 2, &bytesWritten)) return false;
    return true;
}

static bool ReadHttpResponse(HINTERNET hRequest, DWORD& statusCode, std::string& responseBody) {
    statusCode = 0;
    responseBody.clear();
    if (!WinHttpReceiveResponse(hRequest, NULL)) return false;

    DWORD statusSize = sizeof(statusCode);
    WinHttpQueryHeaders(hRequest,
        WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
        WINHTTP_HEADER_NAME_BY_INDEX, &statusCode, &statusSize,
        WINHTTP_NO_HEADER_INDEX);

    DWORD available = 0, bytesRead = 0;
    char buf[8192];
    do {
        if (!WinHttpQueryDataAvailable(hRequest, &available) || available == 0) break;
        DWORD bytesToRead = (available > sizeof(buf)) ? sizeof(buf) : available;
        if (!WinHttpReadData(hRequest, buf, bytesToRead, &bytesRead)) break;
        responseBody.append(buf, bytesRead);
    } while (available > 0);
    return true;
}

bool ParseRclonePath(std::wstring fullPath, std::wstring& fs, std::wstring& remote) {
    NormalizePath(fullPath);
    if (fullPath.length() < 9) return false;
    if (fullPath.length() == 9) { fs = L""; remote = L""; return true; }
    std::wstring pathWithoutProto = fullPath.substr(9);
    size_t firstSlash = pathWithoutProto.find(L'/');
    if (firstSlash == std::wstring::npos) { 
        fs = pathWithoutProto + L":"; remote = L""; 
    } else { 
        fs = pathWithoutProto.substr(0, firstSlash) + L":"; 
        remote = pathWithoutProto.substr(firstSlash + 1); 
    }
    return true;
}

bool IsFileLocked(const std::wstring& filePath) {
    HANDLE hFile = CreateFileW(
        filePath.c_str(),
        GENERIC_READ | GENERIC_WRITE,
        0,
        NULL,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        NULL
    );

    if (hFile == INVALID_HANDLE_VALUE) {
        DWORD err = GetLastError();
        if (err == ERROR_SHARING_VIOLATION || err == ERROR_LOCK_VIOLATION) {
            return true;
        }
    } else {
        CloseHandle(hFile);
    }
    return false;
}

void MonitorAndAutoSync(std::wstring localPath, std::wstring uniqueFolder, std::wstring fs, std::wstring remote) {
    g_ActiveThreads++;
    std::thread([localPath, uniqueFolder, fs, remote]() {
        WIN32_FILE_ATTRIBUTE_DATA fileInfo;
        if (!GetFileAttributesExW(localPath.c_str(), GetFileExInfoStandard, &fileInfo)) {
            g_ActiveThreads--;
            return;
        }
        
        FILETIME lastMod = fileInfo.ftLastWriteTime;
        
        const int CHECK_INTERVAL = 2;
        const int MAX_IDLE_SECONDS = 300;
        const int MAX_LIFESPAN_SECONDS = 12 * 3600;
        
        int maxLifespanLoops = MAX_LIFESPAN_SECONDS / CHECK_INTERVAL;
        int idleSeconds = 0;
        
        while (maxLifespanLoops-- > 0) {
            if (g_PluginUnloading.load()) break;
            std::this_thread::sleep_for(std::chrono::seconds(CHECK_INTERVAL));
            
            if (!GetFileAttributesExW(localPath.c_str(), GetFileExInfoStandard, &fileInfo)) {
                break;
            }

            if (CompareFileTime(&fileInfo.ftLastWriteTime, &lastMod) > 0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(500));
                RcloneClient::CopyLocalToRemote(localPath, fs, remote);
                
                if (GetFileAttributesExW(localPath.c_str(), GetFileExInfoStandard, &fileInfo)) {
                    lastMod = fileInfo.ftLastWriteTime;
                }
                idleSeconds = 0;
            } else {
                idleSeconds += CHECK_INTERVAL;
                if (idleSeconds >= MAX_IDLE_SECONDS) {
                    if (!IsFileLocked(localPath)) {
                        break;
                    }
                }
            }
        }
        
        ::DeleteFileW(localPath.c_str());
        ::RemoveDirectoryW(uniqueFolder.c_str());
        g_ActiveThreads--;
    }).detach();
}

extern "C" __declspec(dllexport) BOOL VFS_Init(LPVFSINITDATA pInitData) { return TRUE; }

extern "C" __declspec(dllexport) void VFS_Uninit() { 
    g_PluginUnloading.store(true);
    while (g_ActiveThreads.load() > 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    RcloneClient::StopDaemon(); 
}

extern "C" __declspec(dllexport) HANDLE VFS_Create(LPGUID pGUID, HWND hwndMsgWindow) {
    if (!RcloneClient::EnsureDaemonStarted()) {
        return NULL;
    }
    RCLONE_VFS_DATA* pData = new RCLONE_VFS_DATA;
    pData->hwndMsgWindow = hwndMsgWindow;
    return (HANDLE)pData;
}

extern "C" __declspec(dllexport) void VFS_Destroy(HANDLE hVFSData) {
    if (hVFSData) delete (RCLONE_VFS_DATA*)hVFSData;
}

enum ConfigControlId {
    IDC_CACHE_LABEL = 201,
    IDC_CACHE_EDIT = 202,
    IDC_CACHE_BROWSE = 203,
    IDC_TEMP_LABEL = 204,
    IDC_TEMP_EDIT = 205,
    IDC_TEMP_BROWSE = 206,
    IDC_CONFIG_NOTE = 207
};

struct ConfigureDialogData {
    std::wstring cacheDir;
    std::wstring tempDir;
};

static void AppendBytes(std::vector<BYTE>& buffer, const void* data, size_t size) {
    const BYTE* p = static_cast<const BYTE*>(data);
    buffer.insert(buffer.end(), p, p + size);
}

static void AppendWord(std::vector<BYTE>& buffer, WORD value) {
    AppendBytes(buffer, &value, sizeof(value));
}

static void AppendDword(std::vector<BYTE>& buffer, DWORD value) {
    AppendBytes(buffer, &value, sizeof(value));
}

static void AppendWideString(std::vector<BYTE>& buffer, const wchar_t* text) {
    AppendBytes(buffer, text, (wcslen(text) + 1) * sizeof(wchar_t));
}

static void AlignDword(std::vector<BYTE>& buffer) {
    while (buffer.size() % 4) buffer.push_back(0);
}

static void AddDialogControl(std::vector<BYTE>& buffer, DWORD style, DWORD exStyle,
                             WORD x, WORD y, WORD cx, WORD cy,
                             WORD id, WORD classAtom, const wchar_t* text) {
    AlignDword(buffer);
    AppendDword(buffer, style);
    AppendDword(buffer, exStyle);
    AppendWord(buffer, x);
    AppendWord(buffer, y);
    AppendWord(buffer, cx);
    AppendWord(buffer, cy);
    AppendWord(buffer, id);
    AppendWord(buffer, 0xFFFF);
    AppendWord(buffer, classAtom);
    AppendWideString(buffer, text);
    AppendWord(buffer, 0);
}

static std::vector<BYTE> BuildConfigureDialogTemplate() {
    std::vector<BYTE> buffer;

    AppendDword(buffer, WS_POPUP | WS_CAPTION | WS_SYSMENU | DS_MODALFRAME | DS_SETFONT | DS_CENTER);
    AppendDword(buffer, 0);
    AppendWord(buffer, 9);
    AppendWord(buffer, 0);
    AppendWord(buffer, 0);
    AppendWord(buffer, 380);
    AppendWord(buffer, 150);
    AppendWord(buffer, 0);
    AppendWord(buffer, 0);
    AppendWideString(buffer, L"Rclone VFS Settings");
    AppendWord(buffer, 9);
    AppendWideString(buffer, L"Segoe UI");

    const DWORD labelStyle = WS_CHILD | WS_VISIBLE | SS_LEFT;
    const DWORD editStyle = WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_BORDER | ES_AUTOHSCROLL;
    const DWORD buttonStyle = WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON;

    AddDialogControl(buffer, labelStyle, 0, 10, 10, 120, 8, IDC_CACHE_LABEL, 0x0082, L"Cache directory:");
    AddDialogControl(buffer, editStyle, 0, 10, 22, 270, 13, IDC_CACHE_EDIT, 0x0081, L"");
    AddDialogControl(buffer, buttonStyle, 0, 288, 21, 50, 14, IDC_CACHE_BROWSE, 0x0080, L"Browse...");

    AddDialogControl(buffer, labelStyle, 0, 10, 44, 120, 8, IDC_TEMP_LABEL, 0x0082, L"Temp directory:");
    AddDialogControl(buffer, editStyle, 0, 10, 56, 270, 13, IDC_TEMP_EDIT, 0x0081, L"");
    AddDialogControl(buffer, buttonStyle, 0, 288, 55, 50, 14, IDC_TEMP_BROWSE, 0x0080, L"Browse...");

    AddDialogControl(buffer, labelStyle, 0, 10, 78, 330, 22, IDC_CONFIG_NOTE, 0x0082,
                     L"These paths are passed to rclone. Leave a field blank to use the default directory under %LOCALAPPDATA%\\DOpusRclone.");

    AddDialogControl(buffer, buttonStyle | BS_DEFPUSHBUTTON, 0, 230, 115, 50, 14, IDOK, 0x0080, L"OK");
    AddDialogControl(buffer, buttonStyle, 0, 288, 115, 50, 14, IDCANCEL, 0x0080, L"Cancel");

    return buffer;
}

static std::wstring GetDialogText(HWND hDlg, int id) {
    HWND hControl = GetDlgItem(hDlg, id);
    int length = GetWindowTextLengthW(hControl);
    std::wstring text((size_t)length + 1, L'\0');
    GetWindowTextW(hControl, text.data(), length + 1);
    text.resize(wcslen(text.c_str()));
    return text;
}

static void BrowseForDirectory(HWND hDlg, int editId) {
    BROWSEINFOW browse = {};
    browse.hwndOwner = hDlg;
    browse.lpszTitle = L"Select directory";
    browse.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
    PIDLIST_ABSOLUTE pidl = SHBrowseForFolderW(&browse);
    if (!pidl) return;

    WCHAR path[MAX_PATH] = { 0 };
    if (SHGetPathFromIDListW(pidl, path)) {
        SetDlgItemTextW(hDlg, editId, path);
    }
    CoTaskMemFree(pidl);
}

static INT_PTR CALLBACK ConfigureDialogProc(HWND hDlg, UINT message, WPARAM wParam, LPARAM lParam) {
    switch (message) {
        case WM_INITDIALOG: {
            ConfigureDialogData* data = reinterpret_cast<ConfigureDialogData*>(lParam);
            if (data) {
                SetDlgItemTextW(hDlg, IDC_CACHE_EDIT, data->cacheDir.c_str());
                SetDlgItemTextW(hDlg, IDC_TEMP_EDIT, data->tempDir.c_str());
            }
            return TRUE;
        }
        case WM_COMMAND:
            switch (LOWORD(wParam)) {
                case IDC_CACHE_BROWSE:
                    BrowseForDirectory(hDlg, IDC_CACHE_EDIT);
                    return TRUE;
                case IDC_TEMP_BROWSE:
                    BrowseForDirectory(hDlg, IDC_TEMP_EDIT);
                    return TRUE;
                case IDOK: {
                    std::wstring cacheDir = GetDialogText(hDlg, IDC_CACHE_EDIT);
                    std::wstring tempDir = GetDialogText(hDlg, IDC_TEMP_EDIT);
                    if (!RcloneClient::SaveDirs(cacheDir, tempDir)) {
                        MessageBoxW(hDlg, L"Could not create one of the specified directories.",
                                    L"Rclone VFS", MB_ICONERROR | MB_OK);
                        return TRUE;
                    }
                    EndDialog(hDlg, IDOK);
                    return TRUE;
                }
                case IDCANCEL:
                    EndDialog(hDlg, IDCANCEL);
                    return TRUE;
            }
            break;
        case WM_CLOSE:
            EndDialog(hDlg, IDCANCEL);
            return TRUE;
    }
    return FALSE;
}

extern "C" __declspec(dllexport) HWND VFS_Configure(HWND hwndParent, HWND hwndNotify, DWORD dwNotifyData) {
    (void)hwndNotify;
    (void)dwNotifyData;
    HRESULT hr = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    ConfigureDialogData data{ RcloneClient::GetCacheDir(), RcloneClient::GetTempDir() };
    std::vector<BYTE> dialogTemplate = BuildConfigureDialogTemplate();
    INT_PTR result = DialogBoxIndirectParamW(GetModuleHandleW(NULL),
        reinterpret_cast<LPCDLGTEMPLATEW>(dialogTemplate.data()),
        hwndParent, ConfigureDialogProc, reinterpret_cast<LPARAM>(&data));
    if (SUCCEEDED(hr)) CoUninitialize();

    if (result == IDOK) {
        RcloneClient::RestartDaemon();
    }
    return (HWND)(result == IDOK);
}

extern "C" __declspec(dllexport) BOOL VFS_IdentifyW(LPVFSPLUGININFOW lpVFSInfo) {
    lpVFSInfo->idPlugin = GUIDPlugin_Rclone;
    lpVFSInfo->dwFlags = VFSF_CANCONFIGURE;
    
    lpVFSInfo->dwCapabilities = VFSCAPABILITY_MOVEBYRENAME | VFSCAPABILITY_CASESENSITIVE | VFSCAPABILITY_RANDOMSEEK |
                                VFSCAPABILITY_LETMEDOPARENTS | VFSCAPABILITY_POSTCOPYREREAD;
    lpVFSInfo->dwOpusVerMajor = 9;
    lpVFSInfo->dwOpusVerMinor = 0;

    if (lpVFSInfo->lpszHandlePrefix) StringCchCopyW(lpVFSInfo->lpszHandlePrefix, lpVFSInfo->cchHandlePrefixMax, L"rclone://");
    if (lpVFSInfo->lpszName) StringCchCopyW(lpVFSInfo->lpszName, lpVFSInfo->cchNameMax, L"Rclone");

    if (lpVFSInfo->lpszDescription) {
        StringCchCopyW(lpVFSInfo->lpszDescription, lpVFSInfo->cchDescriptionMax, 
            L"Cloud storage integration via Rclone.");
    }
    return TRUE;
}

extern "C" __declspec(dllexport) BOOL VFS_PropGetW(HANDLE hData, vfsProperty propId, LPVOID lpPropData, LPVOID lpData1, LPVOID lpData2, LPVOID lpData3) {
    switch (propId) {
        case VFSPROP_FUNCAVAILABILITY: {
            unsigned __int64* pAvail = (unsigned __int64*)lpPropData;
            unsigned __int64 supported = VFSFUNCAVAIL_COPY | VFSFUNCAVAIL_MOVE | VFSFUNCAVAIL_DELETE |
                                         VFSFUNCAVAIL_MAKEDIR | VFSFUNCAVAIL_RENAME | VFSFUNCAVAIL_PROPERTIES |
                                         VFSFUNCAVAIL_SETATTR | VFSFUNCAVAIL_SETTIME | VFSFUNCAVAIL_SETCOMMENT |
                                         VFSFUNCAVAIL_CLIPCOPY | VFSFUNCAVAIL_CLIPCUT | VFSFUNCAVAIL_CLIPPASTE |
                                         VFSFUNCAVAIL_VIEWLARGEICONS | VFSFUNCAVAIL_VIEWSMALLICONS |
                                         VFSFUNCAVAIL_VIEWLIST | VFSFUNCAVAIL_VIEWDETAILS |
                                         VFSFUNCAVAIL_VIEWTHUMBNAIL | VFSFUNCAVAIL_VIEWTILE;
            *pAvail &= supported;
            return TRUE;
        }
        case VFSPROP_GETVALIDACTIONS: {
            return TRUE;
        }
        case VFSPROP_CANSHOWSUBFOLDERS:
        case VFSPROP_SHOWTHUMBNAILS:
        case VFSPROP_USEFULLRENAME:
            *reinterpret_cast<LPBOOL>(lpPropData) = TRUE;
            return TRUE;
        case VFSPROP_SHOWFILEINFO:
            *reinterpret_cast<LPBOOL>(lpPropData) = FALSE;
            return TRUE;
    }
    return FALSE;
}

extern "C" __declspec(dllexport) int VFS_ContextVerbW(HANDLE hData, LPVFSFUNCDATA lpFuncData, LPVFSCONTEXTVERBDATAW lpVerbData) {
    if (!lpVerbData || !lpVerbData->lpszPath) return VFSCVRES_FAIL;

    if (!RcloneClient::EnsureDaemonStarted()) return VFSCVRES_FAIL;

    if (lpVerbData->dwFlags & DOPUSCVF_ISDIR) {
        StringCchCopyW(lpVerbData->lpszNewPath, lpVerbData->cchNewPathMax, lpVerbData->lpszPath);
        return VFSCVRES_CHANGEDIR; 
    } 

    bool isDefaultOpen = (lpVerbData->lpszVerb == NULL || _wcsicmp(lpVerbData->lpszVerb, L"open") == 0);
    
    if (isDefaultOpen) {
        std::wstring fs, remote;
        if (!ParseRclonePath(lpVerbData->lpszPath, fs, remote)) return VFSCVRES_FAIL;

        WCHAR tempPath[MAX_PATH];
        GetTempPathW(MAX_PATH, tempPath);
        WCHAR folderName[64];
        static std::atomic<int> s_tempCounter(0);
        StringCchPrintfW(folderName, 64, L"DOpusRCL.%lu.%lu.%d\\", GetCurrentProcessId(), GetTickCount(), ++s_tempCounter);
        std::wstring uniqueFolder = std::wstring(tempPath) + folderName;
        CreateDirectoryW(uniqueFolder.c_str(), NULL);

        std::wstring remoteStr = remote;
        size_t slashPos = remoteStr.find_last_of(L"\\/");
        std::wstring fileName = (slashPos != std::wstring::npos) ? remoteStr.substr(slashPos + 1) : remoteStr;
        std::wstring localFile = uniqueFolder + fileName;

        if (!RcloneClient::CopyFileToLocal(fs, remote, localFile)) {
            RemoveDirectoryW(uniqueFolder.c_str());
            return VFSCVRES_FAIL;
        }

        MonitorAndAutoSync(localFile, uniqueFolder, fs, remote);
        StringCchCopyW(lpVerbData->lpszNewPath, lpVerbData->cchNewPathMax, localFile.c_str());
        return VFSCVRES_CHANGE; 
    }
    return VFSCVRES_FAIL; 
}

extern "C" __declspec(dllexport) BOOL VFS_GetPathDisplayNameW(HANDLE hData, LPWSTR lpszPath, LPWSTR lpszDisplayName, int cbDisplayNameMax) {
    if (!lpszPath || !lpszDisplayName) return FALSE;
    std::wstring path(lpszPath); NormalizePath(path);
    if (path.length() <= 9) { StringCchCopyW(lpszDisplayName, cbDisplayNameMax, L"Rclone"); return TRUE; }
    size_t lastSlash = path.find_last_of(L'/');
    if (lastSlash != std::wstring::npos && lastSlash >= 8) { StringCchCopyW(lpszDisplayName, cbDisplayNameMax, path.substr(lastSlash + 1).c_str()); return TRUE; }
    return FALSE;
}

extern "C" __declspec(dllexport) LPVFSFILEDATAHEADER VFS_GetFileInformationW(HANDLE hData, LPVFSFUNCDATA lpFuncData, LPWSTR lpszPath, HANDLE hHeap, DWORD dwFlags) {
    if (!lpszPath || !hHeap || hHeap == INVALID_HANDLE_VALUE) return NULL;

    if (!RcloneClient::EnsureDaemonStarted()) {
        SetLastError(ERROR_PATH_NOT_FOUND);
        return NULL;
    }

    std::wstring fs, remote; 
    if (!ParseRclonePath(lpszPath, fs, remote)) {
        SetLastError(ERROR_PATH_NOT_FOUND);
        return NULL;
    }
    
    RcloneFileInfo info; 
    bool isRoot = remote.empty();
    
    if (!isRoot && !RcloneClient::Stat(fs, remote, info)) { 
        SetLastError(ERROR_PATH_NOT_FOUND); 
        return NULL; 
    }

    LPVFSFILEDATAHEADER lpFDH = (LPVFSFILEDATAHEADER)HeapAlloc(hHeap, HEAP_ZERO_MEMORY, sizeof(VFSFILEDATAHEADER) + sizeof(VFSFILEDATAW));
    if (!lpFDH) return NULL;
    
    lpFDH->cbSize = sizeof(VFSFILEDATAHEADER); 
    lpFDH->iNumItems = 1; 
    lpFDH->cbFileDataSize = sizeof(VFSFILEDATAW);
    LPVFSFILEDATAW lpFileData = (LPVFSFILEDATAW)(lpFDH + 1);
    
    WCHAR dispName[MAX_PATH] = { 0 }; 
    VFS_GetPathDisplayNameW(hData, lpszPath, dispName, MAX_PATH);
    std::wstring nameStr = dispName;
    size_t pos = nameStr.find_last_of(L"\\/");
    if (pos != std::wstring::npos) nameStr = nameStr.substr(pos + 1);
    
    StringCchCopyW(lpFileData->wfdData.cFileName, MAX_PATH, nameStr.c_str());
    lpFileData->wfdData.dwFileAttributes = (isRoot || info.isDir) ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL; 
    
    ULARGE_INTEGER sz; sz.QuadPart = info.size; 
    lpFileData->wfdData.nFileSizeHigh = sz.HighPart; 
    lpFileData->wfdData.nFileSizeLow = sz.LowPart;
    lpFileData->wfdData.ftLastWriteTime = info.modTime;
    
    return lpFDH;
}

extern "C" __declspec(dllexport) BOOL VFS_GetFileAttrW(HANDLE hData, LPVFSFUNCDATA lpFuncData, LPWSTR lpszPath, LPDWORD lpdwAttr) {
    if (!lpszPath || !lpdwAttr) return FALSE;
    std::wstring fs, remote; 
    if (!ParseRclonePath(lpszPath, fs, remote)) {
        SetLastError(ERROR_PATH_NOT_FOUND);
        return FALSE;
    }
    
    if (remote.empty()) { 
        *lpdwAttr = FILE_ATTRIBUTE_DIRECTORY; 
        return TRUE; 
    }
    
    RcloneFileInfo info;
    if (RcloneClient::Stat(fs, remote, info)) { 
        *lpdwAttr = info.isDir ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL; 
        return TRUE; 
    }
    
    SetLastError(ERROR_FILE_NOT_FOUND); 
    return FALSE; 
}

extern "C" __declspec(dllexport) BOOL VFS_ReadDirectoryW(HANDLE hData, LPVFSFUNCDATA lpFuncData, LPVFSREADDIRDATAW lpRDD) {
    if (!lpRDD) return FALSE;
    if (lpRDD->vfsReadOp == VFSREAD_FREEDIRCLOSE || lpRDD->vfsReadOp == VFSREAD_FREEDIR) return TRUE;

    if (lpRDD->vfsReadOp == VFSREAD_CHANGEDIR || lpRDD->vfsReadOp == VFSREAD_NORMAL || lpRDD->vfsReadOp == VFSREAD_REFRESH ||
        lpRDD->vfsReadOp == VFSREAD_PARENT || lpRDD->vfsReadOp == VFSREAD_ROOT ||
        lpRDD->vfsReadOp == VFSREAD_BACK || lpRDD->vfsReadOp == VFSREAD_FORWARD) {
        std::wstring fs, remote;
        if (!ParseRclonePath(lpRDD->lpszPath, fs, remote)) {
            SetLastError(ERROR_PATH_NOT_FOUND);
            return FALSE;
        }
        
        if (lpRDD->hAbortEvent && WaitForSingleObject(lpRDD->hAbortEvent, 0) == WAIT_OBJECT_0) {
            SetLastError(ERROR_CANCELLED);
            return FALSE;
        }

        if (fs.empty()) {
            if (lpRDD->vfsReadOp == VFSREAD_CHANGEDIR) return TRUE;
            auto remotes = RcloneClient::ListRemotes();
            int numItems = (int)remotes.size();
            size_t allocSize = sizeof(VFSFILEDATAHEADER) + (sizeof(VFSFILEDATAW) * (numItems > 0 ? numItems : 1));
            LPVFSFILEDATAHEADER lpFDH = (LPVFSFILEDATAHEADER)HeapAlloc(lpRDD->hMemHeap, HEAP_ZERO_MEMORY, allocSize);
            if (!lpFDH) return FALSE;
            
            lpFDH->cbSize = sizeof(VFSFILEDATAHEADER); lpFDH->iNumItems = numItems; lpFDH->cbFileDataSize = sizeof(VFSFILEDATAW); 
            if (numItems > 0) {
                LPVFSFILEDATAW lpFileData = (LPVFSFILEDATAW)(lpFDH + 1);
                for (int i = 0; i < numItems; ++i) {
                    if (lpRDD->hAbortEvent && WaitForSingleObject(lpRDD->hAbortEvent, 0) == WAIT_OBJECT_0) break;
                    StringCchCopyW(lpFileData[i].wfdData.cFileName, MAX_PATH, remotes[i].c_str());
                    lpFileData[i].wfdData.dwFileAttributes = FILE_ATTRIBUTE_DIRECTORY;
                    GetSystemTimeAsFileTime(&lpFileData[i].wfdData.ftLastWriteTime);
                }
            }
            lpRDD->lpFileData = lpFDH;
            return TRUE;
        }

        RcloneFileInfo dirInfo;
        if (!RcloneClient::Stat(fs, remote, dirInfo)) {
            SetLastError(ERROR_PATH_NOT_FOUND);
            return FALSE;
        }
        if (!dirInfo.isDir) {
            SetLastError(ERROR_DIRECTORY);
            return FALSE;
        }
        
        if (lpRDD->vfsReadOp == VFSREAD_CHANGEDIR) return TRUE; 

        auto fileList = RcloneClient::ListDirectory(fs, remote);
        int numItems = (int)fileList.size();
        
        size_t allocSize = sizeof(VFSFILEDATAHEADER) + (sizeof(VFSFILEDATAW) * (numItems > 0 ? numItems : 1));
        LPVFSFILEDATAHEADER lpFDH = (LPVFSFILEDATAHEADER)HeapAlloc(lpRDD->hMemHeap, HEAP_ZERO_MEMORY, allocSize);
        if (!lpFDH) return FALSE;
        
        lpFDH->cbSize = sizeof(VFSFILEDATAHEADER); 
        lpFDH->iNumItems = numItems;
        lpFDH->cbFileDataSize = sizeof(VFSFILEDATAW);

        if (numItems > 0) {
            LPVFSFILEDATAW lpFileData = (LPVFSFILEDATAW)(lpFDH + 1);
            for (int i = 0; i < numItems; ++i) {
                if (lpRDD->hAbortEvent && WaitForSingleObject(lpRDD->hAbortEvent, 0) == WAIT_OBJECT_0) break;
                
                std::wstring nameStr = fileList[i].name;
                size_t pos = nameStr.find_last_of(L"\\/");
                if (pos != std::wstring::npos) nameStr = nameStr.substr(pos + 1);

                StringCchCopyW(lpFileData[i].wfdData.cFileName, MAX_PATH, nameStr.c_str());
                lpFileData[i].wfdData.dwFileAttributes = fileList[i].isDir ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
                ULARGE_INTEGER sz; sz.QuadPart = fileList[i].size;
                lpFileData[i].wfdData.nFileSizeHigh = sz.HighPart; lpFileData[i].wfdData.nFileSizeLow = sz.LowPart;
                lpFileData[i].wfdData.ftLastWriteTime = fileList[i].modTime;
            }
        }
        
        lpRDD->lpFileData = lpFDH;
        return TRUE;
    }
    SetLastError(ERROR_NO_MORE_FILES);
    return FALSE;
}

extern "C" __declspec(dllexport) HANDLE VFS_CreateFileW(HANDLE hData, LPVFSFUNCDATA lpFuncData, LPWSTR lpszFile, DWORD dwMode, DWORD dwFlagsAndAttr, DWORD dwFlags, LPFILETIME lpFT) {
    std::wstring fs, remote; if (!ParseRclonePath(lpszFile, fs, remote)) return NULL;
    
    bool isWrite = (dwMode & GENERIC_WRITE) != 0;
    VFS_FILE_CONTEXT* ctx = new VFS_FILE_CONTEXT();
    ctx->isWrite = isWrite;
    ctx->targetFs = fs;
    ctx->targetRemote = remote;

    if (isWrite) {
        std::wstring uploadDir = L"";
        std::wstring fileNameW = remote;
        size_t lastSlash = remote.find_last_of(L"\\/");
        if (lastSlash != std::wstring::npos) {
            uploadDir = remote.substr(0, lastSlash);
            fileNameW = remote.substr(lastSlash + 1);
        }

        std::string urlPath = "/operations/uploadfile?fs=" + UrlEncode(WideToUtf8(fs)) + "&remote=" + UrlEncode(WideToUtf8(uploadDir));
        std::wstring wUrlPath = Utf8ToWide(urlPath);

        ctx->hHttpRequest = WinHttpOpenRequest(RcloneClient::s_hConnect, L"POST", wUrlPath.c_str(),
                                               NULL, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, 0);
        if (!ctx->hHttpRequest) { delete ctx; return NULL; }

        std::wstring headers = L"Authorization: Basic " + Utf8ToWide(RcloneClient::Base64Encode("opus:" + RcloneClient::s_rcPass)) + L"\r\n"
                               L"Transfer-Encoding: chunked\r\n"
                               L"Content-Type: multipart/form-data; boundary=----DOpusRcloneBoundaryXYZ\r\n";

        if (!WinHttpSendRequest(ctx->hHttpRequest, headers.c_str(), -1,
                                WINHTTP_NO_REQUEST_DATA, 0, WINHTTP_IGNORE_REQUEST_TOTAL_LENGTH, 0)) {
            delete ctx;
            return NULL;
        }

        std::string utf8FileName = WideToUtf8(fileNameW);
        std::string preamble = "------DOpusRcloneBoundaryXYZ\r\n"
                               "Content-Disposition: form-data; name=\"file\"; filename=\"" + utf8FileName + "\"\r\n"
                               "Content-Type: application/octet-stream\r\n\r\n";

        if (!WriteHttpChunk(ctx->hHttpRequest, preamble.data(), (DWORD)preamble.size())) {
            delete ctx;
            return NULL;
        }
    } else {
        RcloneFileInfo info;
        if (!RcloneClient::Stat(fs, remote, info)) {
            delete ctx;
            SetLastError(ERROR_FILE_NOT_FOUND);
            return NULL;
        }
        ctx->fileSize = info.size;
        
        if (!ctx->StartStreamProcess()) {
            delete ctx;
            return NULL;
        }
    }
    return (HANDLE)ctx;
}

extern "C" __declspec(dllexport) BOOL VFS_ReadFile(HANDLE hVFSData, LPVFSFUNCDATA lpFuncData, HANDLE hFile, LPVOID lpData, DWORD dwSize, LPDWORD lpdwReadSize) {
    VFS_FILE_CONTEXT* ctx = (VFS_FILE_CONTEXT*)hFile; 
    if (!ctx || ctx->isWrite) return FALSE;

    if (ctx->seekPos != ctx->streamPos || !ctx->hReadPipe) {
        if (!ctx->StartStreamProcess()) return FALSE;
    }

    BOOL res = ::ReadFile(ctx->hReadPipe, lpData, dwSize, lpdwReadSize, NULL);
    if (res && *lpdwReadSize > 0) {
        ctx->seekPos += *lpdwReadSize;
        ctx->streamPos += *lpdwReadSize;
    }
    return res;
}

extern "C" __declspec(dllexport) BOOL VFS_WriteFile(HANDLE hVFSData, LPVFSFUNCDATA lpFuncData, HANDLE hFile, LPVOID lpData, DWORD dwSize, BOOL fFlush, LPDWORD lpdwWriteSize) {
    VFS_FILE_CONTEXT* ctx = (VFS_FILE_CONTEXT*)hFile; 
    if (!ctx || !ctx->isWrite || !ctx->hHttpRequest) return FALSE;
    if (dwSize == 0) return TRUE;

    if (!WriteHttpChunk(ctx->hHttpRequest, lpData, dwSize)) {
        ctx->writeFailed = true;
        return FALSE;
    }

    ctx->fileSize += dwSize;
    if (lpdwWriteSize) *lpdwWriteSize = dwSize;
    return TRUE;
}

extern "C" __declspec(dllexport) BOOL VFS_SeekFile(HANDLE hVFSData, LPVFSFUNCDATA lpFuncData, HANDLE hFile, __int64 iPos, DWORD dwMethod, DWORD dwFlags, unsigned __int64* piNewPos) {
    VFS_FILE_CONTEXT* ctx = (VFS_FILE_CONTEXT*)hFile; 
    if (!ctx) return FALSE;

    if (ctx->isWrite) {
        return FALSE; 
    } else {
        uint64_t newPos = 0;
        if (dwMethod == FILE_BEGIN) newPos = iPos;
        else if (dwMethod == FILE_CURRENT) newPos = ctx->seekPos + iPos;
        else if (dwMethod == FILE_END) newPos = ctx->fileSize + iPos;
        
        ctx->seekPos = newPos;
        if (piNewPos) *piNewPos = newPos;
        return TRUE;
    }
}
extern "C" __declspec(dllexport) BOOL VFS_GetFileSizeW(HANDLE hVFSData, LPVFSFUNCDATA lpFuncData, LPWSTR lpszPath, HANDLE hFile, unsigned __int64* piFileSize) {
    if (hFile) {
        VFS_FILE_CONTEXT* ctx = (VFS_FILE_CONTEXT*)hFile;
        if (piFileSize) *piFileSize = ctx->fileSize;
        return TRUE;
    } else if (lpszPath) {
        std::wstring fs, remote;
        if (ParseRclonePath(lpszPath, fs, remote)) {
            RcloneFileInfo info;
            if (RcloneClient::Stat(fs, remote, info)) {
                if (piFileSize) *piFileSize = info.size;
                return TRUE;
            }
        }
    }
    return FALSE;
}

extern "C" __declspec(dllexport) void VFS_CloseFile(HANDLE hVFSData, LPVFSFUNCDATA lpFuncData, HANDLE hFile) {
    VFS_FILE_CONTEXT* ctx = (VFS_FILE_CONTEXT*)hFile; 
    if (!ctx) return;

    if (ctx->isWrite && ctx->hHttpRequest) {
        bool uploaded = false;
        DWORD statusCode = 0;
        std::string responseBody;
        std::string epilogue = "\r\n------DOpusRcloneBoundaryXYZ--\r\n";

        if (!ctx->writeFailed && WriteHttpChunk(ctx->hHttpRequest, epilogue.data(), (DWORD)epilogue.size())) {
            DWORD bw = 0;
            if (WinHttpWriteData(ctx->hHttpRequest, "0\r\n\r\n", 5, &bw)
                && ReadHttpResponse(ctx->hHttpRequest, statusCode, responseBody)) {
                if (statusCode >= 200 && statusCode < 300) {
                    RcloneClient::InvalidateCache();
                    RcloneFileInfo info;
                    uploaded = RcloneClient::Stat(ctx->targetFs, ctx->targetRemote, info)
                               && !info.isDir && info.size == ctx->fileSize;
                }
            }
        }

        if (!uploaded) {
            SetLastError(ERROR_WRITE_FAULT);
            HWND hwndParent = NULL;
            if (hVFSData) hwndParent = ((RCLONE_VFS_DATA*)hVFSData)->hwndMsgWindow;
            std::wstring message = L"Rclone upload failed";
            if (statusCode != 0) message += L" (HTTP " + std::to_wstring(statusCode) + L")";
            message += L":\n" + ctx->targetFs + ctx->targetRemote
                     + L"\n\nThe remote file was not uploaded or differs from the local file.";
            if (!responseBody.empty()) {
                message += L"\n\nrclone: " + Utf8ToWide(responseBody.substr(0, 2000));
            }
            MessageBoxW(hwndParent, message.c_str(), L"Rclone VFS", MB_ICONERROR | MB_OK);
        }
    }

    delete ctx;
}
extern "C" __declspec(dllexport) BOOL VFS_DeleteFileW(HANDLE hData, LPVFSFUNCDATA lpFuncData, LPWSTR lpszFile) {
    std::wstring fs, remote; if (!ParseRclonePath(lpszFile, fs, remote)) return FALSE;
    if (RcloneClient::DeleteFile(fs, remote)) {
        return TRUE;
    }
    SetLastError(ERROR_ACCESS_DENIED);
    return FALSE;
}

extern "C" __declspec(dllexport) HWND VFS_PropertiesW(HANDLE hVFSData, LPVFSFUNCDATA lpFuncData, HWND hwndParent, LPWSTR lpszFiles) {
    if (!lpszFiles) return NULL;
    std::wstring targetPath = lpszFiles; 
    if (targetPath.empty()) return NULL;

    std::wstring fs, remote;
    if (!ParseRclonePath(targetPath, fs, remote)) return NULL;

    RcloneFileInfo info;
    if (!RcloneClient::Stat(fs, remote, info)) {
        MessageBoxW(hwndParent, 
            L"Failed to fetch remote file information.\nIt may have been deleted or the network is unreachable.", 
            L"Properties Error", 
            MB_ICONERROR | MB_OK);
        return NULL;
    }

    WCHAR msg[1024];
    if (info.isDir) {
        StringCchPrintfW(msg, 1024, 
            L"Name:\t%s\nType:\tDirectory\nPath:\t%s", 
            info.name.empty() ? L"Root" : info.name.c_str(), 
            targetPath.c_str());
    } else {
        double mbSize = (double)info.size / (1024.0 * 1024.0);
        StringCchPrintfW(msg, 1024, 
            L"Name:\t%s\nType:\tFile\nPath:\t%s\nSize:\t%llu Bytes (%.2f MB)", 
            info.name.c_str(), 
            targetPath.c_str(), 
            info.size, 
            mbSize);
    }

    MessageBoxW(hwndParent, msg, L"Rclone VFS Properties", MB_ICONINFORMATION | MB_OK);
    return NULL; 
}

extern "C" __declspec(dllexport) BOOL VFS_RemoveDirectoryW(HANDLE hData, LPVFSFUNCDATA lpFuncData, LPWSTR lpszPath) {
    std::wstring fs, remote; if (!ParseRclonePath(lpszPath, fs, remote)) return FALSE;
    if (RcloneClient::RemoveDir(fs, remote)) {
        return TRUE;
    }
    SetLastError(ERROR_DIR_NOT_EMPTY);
    return FALSE;
}

extern "C" __declspec(dllexport) BOOL VFS_GetPathParentRootW(HANDLE hData, LPWSTR lpszPath, BOOL fRoot, LPWSTR lpszNewPath, int cbNewPathMax) {
    if (!lpszPath || !lpszNewPath) return FALSE;
    std::wstring path(lpszPath); NormalizePath(path);
    if (path.length() <= 9) return FALSE;
    if (fRoot) { StringCchCopyW(lpszNewPath, cbNewPathMax, L"rclone://"); return TRUE; }
    size_t lastSlash = path.find_last_of(L'/');
    if (lastSlash == std::wstring::npos || lastSlash < 9) { StringCchCopyW(lpszNewPath, cbNewPathMax, L"rclone://"); return TRUE; }
    StringCchCopyW(lpszNewPath, cbNewPathMax, path.substr(0, lastSlash).c_str()); return TRUE;
}

extern "C" __declspec(dllexport) BOOL VFS_GetFreeDiskSpaceW(HANDLE hData, LPVFSFUNCDATA lpFuncData, LPWSTR lpszPath, unsigned __int64* piFreeBytesAvailable, unsigned __int64* piTotalBytes, unsigned __int64* piTotalFreeBytes) {
    if (piFreeBytesAvailable) *piFreeBytesAvailable = 1000000000000ULL;
    if (piTotalBytes) *piTotalBytes = 1000000000000ULL;
    if (piTotalFreeBytes) *piTotalFreeBytes = 1000000000000ULL;
    return TRUE;
}

extern "C" __declspec(dllexport) BOOL VFS_CreateDirectoryW(HANDLE hData, LPVFSFUNCDATA lpFuncData, LPWSTR lpszPath, DWORD dwFlags) {
    std::wstring fs, remote; 
    if (!ParseRclonePath(lpszPath, fs, remote)) return FALSE;
    return RcloneClient::MakeDir(fs, remote) ? TRUE : FALSE;
}

extern "C" __declspec(dllexport) BOOL VFS_RenameFileW(HANDLE hData, LPVFSFUNCDATA lpFuncData, LPWSTR lpszOldName, LPWSTR lpszNewName) {
    std::wstring srcFs, srcRemote, dstFs, dstRemote;
    if (!ParseRclonePath(lpszOldName, srcFs, srcRemote)) return FALSE;
    if (!ParseRclonePath(lpszNewName, dstFs, dstRemote)) return FALSE;
    return RcloneClient::Move(srcFs, srcRemote, dstFs, dstRemote) ? TRUE : FALSE;
}

extern "C" __declspec(dllexport) BOOL VFS_MoveFileW(HANDLE hData, LPVFSFUNCDATA lpFuncData, LPWSTR lpszOldName, LPWSTR lpszNewName) {
    return VFS_RenameFileW(hData, lpFuncData, lpszOldName, lpszNewName);
}

extern "C" __declspec(dllexport) BOOL VFS_SetFileAttrW(HANDLE hData, LPVFSFUNCDATA lpFuncData, LPWSTR lpszPath, DWORD dwAttr, BOOL fForDelete) {
    return TRUE;
}

extern "C" __declspec(dllexport) BOOL VFS_SetFileTimeW(HANDLE hData, LPVFSFUNCDATA lpFuncData, LPWSTR lpszPath, LPFILETIME lpCreationTime, LPFILETIME lpLastAccessTime, LPFILETIME lpLastWriteTime) {
    return TRUE; 
}

extern "C" __declspec(dllexport) BOOL VFS_SetFileCommentW(HANDLE hData, LPVFSFUNCDATA lpFuncData, LPWSTR lpszPath, LPWSTR lpszComment) {
    return TRUE;
}

extern "C" __declspec(dllexport) BOOL VFS_USBSafe(LPOPUSUSBSAFEDATA pUSBSafeData) {
    return TRUE;
}

extern "C" __declspec(dllexport) long VFS_GetLastError(HANDLE hData) {
    return GetLastError(); 
}
