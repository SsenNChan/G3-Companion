#pragma once
#include <windows.h>
#include <string>

namespace SettingsFile {
inline std::wstring Path(const std::wstring& directory){return directory+L"\\settings.ini";}

inline DWORD MigrateLegacy(const std::wstring& directory,const std::wstring& path){
    const DWORD current=GetFileAttributesW(path.c_str());
    if(current!=INVALID_FILE_ATTRIBUTES)return current&FILE_ATTRIBUTE_DIRECTORY?ERROR_DIRECTORY:ERROR_SUCCESS;
    const DWORD currentError=GetLastError();
    if(currentError!=ERROR_FILE_NOT_FOUND&&currentError!=ERROR_PATH_NOT_FOUND)return currentError;

    const auto legacy=directory+L"\\settings-0.0.7-alpha.ini";
    const DWORD previous=GetFileAttributesW(legacy.c_str());
    if(previous==INVALID_FILE_ATTRIBUTES){
        const DWORD error=GetLastError();
        return error==ERROR_FILE_NOT_FOUND||error==ERROR_PATH_NOT_FOUND?ERROR_SUCCESS:error;
    }
    if(previous&FILE_ATTRIBUTE_DIRECTORY)return ERROR_DIRECTORY;
    if(MoveFileW(legacy.c_str(),path.c_str()))return ERROR_SUCCESS;

    const DWORD error=GetLastError();
    if(error==ERROR_FILE_NOT_FOUND||error==ERROR_ALREADY_EXISTS||error==ERROR_FILE_EXISTS){
        const DWORD attributes=GetFileAttributesW(path.c_str());
        if(attributes!=INVALID_FILE_ATTRIBUTES&&!(attributes&FILE_ATTRIBUTE_DIRECTORY))return ERROR_SUCCESS;
    }
    return error;
}
}
