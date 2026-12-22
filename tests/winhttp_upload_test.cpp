#include <windows.h>
#include <winhttp.h>
#include <string>
#include <vector>
#include <cstdio>

#pragma comment(lib, "winhttp.lib")

static std::string Utf8(const std::wstring& s) {
    if (s.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0, nullptr, nullptr);
    std::string out(n, 0);
    WideCharToMultiByte(CP_UTF8, 0, s.data(), (int)s.size(), out.data(), n, nullptr, nullptr);
    return out;
}

static std::string UrlEncode(const std::string& s) {
    static const char* hex = "0123456789ABCDEF";
    std::string out;
    for (unsigned char c : s) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') out += (char)c;
        else { out += '%'; out += hex[c >> 4]; out += hex[c & 15]; }
    }
    return out;
}

static bool WriteChunk(HINTERNET req, const void* data, DWORD size) {
    char h[32];
    sprintf_s(h, "%X\r\n", size);
    DWORD n = 0;
    if (!WinHttpWriteData(req, h, (DWORD)strlen(h), &n)) return false;
    if (size && !WinHttpWriteData(req, const_cast<void*>(data), size, &n)) return false;
    if (!WinHttpWriteData(req, "\r\n", 2, &n)) return false;
    return true;
}

int wmain(int argc, wchar_t** argv) {
    if (argc < 3) { wprintf(L"usage: test <file> <destdir>\n"); return 2; }
    FILE* f = nullptr; _wfopen_s(&f, argv[1], L"rb");
    if (!f) { wprintf(L"open test file failed\n"); return 2; }
    fseek(f, 0, SEEK_END); long long sz = _ftelli64(f); fseek(f, 0, SEEK_SET);
    std::vector<char> data((size_t)sz);
    if (sz && fread(data.data(), 1, (size_t)sz, f) != (size_t)sz) { fclose(f); wprintf(L"read test file failed\n"); return 2; }
    fclose(f);

    std::string path = "/operations/uploadfile?fs=" + UrlEncode(Utf8(argv[2])) + "&remote=";
    HINTERNET session = WinHttpOpen(L"DOpusRclone test/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    HINTERNET conn = WinHttpConnect(session, L"127.0.0.1", 5572, 0);
    HINTERNET req = WinHttpOpenRequest(conn, L"POST", std::wstring(path.begin(), path.end()).c_str(), nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, 0);
    std::wstring headers = L"Authorization: Basic b3B1czp0ZXN0\r\nTransfer-Encoding: chunked\r\nContent-Type: multipart/form-data; boundary=----DOpusRcloneBoundaryXYZ\r\n";
    bool ok = req && WinHttpSendRequest(req, headers.c_str(), (DWORD)-1, WINHTTP_NO_REQUEST_DATA, 0, WINHTTP_IGNORE_REQUEST_TOTAL_LENGTH, 0);
    const std::string preamble = "------DOpusRcloneBoundaryXYZ\r\nContent-Disposition: form-data; name=\"file\"; filename=\"test-upload.bin\"\r\nContent-Type: application/octet-stream\r\n\r\n";
    const std::string epilogue = "\r\n------DOpusRcloneBoundaryXYZ--\r\n";
    if (ok) ok = WriteChunk(req, preamble.data(), (DWORD)preamble.size());
    if (ok) {
        for (size_t i = 0; i < data.size(); i += 8192) {
            size_t n = data.size() - i;
            if (n > 8192) n = 8192;
            if (!WriteChunk(req, data.data() + i, (DWORD)n)) { ok = false; break; }
        }
    }
    if (ok) ok = WriteChunk(req, epilogue.data(), (DWORD)epilogue.size());
    DWORD bw = 0;
    if (ok) ok = WinHttpWriteData(req, "0\r\n\r\n", 5, &bw) != 0;
    DWORD status = 0;
    std::string response;
    if (ok && WinHttpReceiveResponse(req, nullptr)) {
        DWORD statusSize = sizeof(status);
        WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &status, &statusSize, WINHTTP_NO_HEADER_INDEX);
        DWORD avail = 0, read = 0; char buf[4096];
        do {
            if (!WinHttpQueryDataAvailable(req, &avail) || !avail) break;
            DWORD take = avail > sizeof(buf) ? sizeof(buf) : avail;
            if (!WinHttpReadData(req, buf, take, &read)) break;
            response.append(buf, read);
        } while (avail > 0);
    }
    printf("http_status=%lu response=%s\n", (unsigned long)status, response.c_str());
    if (req) WinHttpCloseHandle(req);
    if (conn) WinHttpCloseHandle(conn);
    if (session) WinHttpCloseHandle(session);
    return status == 200 ? 0 : 1;
}
