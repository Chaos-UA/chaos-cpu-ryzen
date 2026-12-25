#pragma once
#include <windows.h>
#include <string>

namespace chaos {

// Bottom-center layered toast: fades in, holds a few seconds, fades out.
// Must only be called from the UI thread (window creation).
void ShowToast(HWND owner, std::wstring text);

} // namespace chaos
