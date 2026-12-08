#pragma once
#include <windows.h>
#include <string>
namespace veyra::virtualcam {
HRESULT registerModule(const wchar_t* absoluteDllPath,bool x86,bool machine=false);
HRESULT unregisterModule(bool x86,bool machine=false);
std::wstring registeredModule(bool x86,bool machine=false);
// PushFPS 4.6: whether the camera's entry in the video input category is there, in that registry view.
bool registeredDeviceEntry(HKEY root,bool x86);
}
