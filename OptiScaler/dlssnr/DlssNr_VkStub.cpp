#include "pch.h"
#include "DlssNrFinished_Vk.h"

// NODIX: the Vulkan side of DLSS 5 NR is not in this build yet (DirectX 12 first).
namespace DlssNr
{
std::string FinishedVkStatus() { return "Vulkan: not in this build (DirectX 12 only)."; }
} // namespace DlssNr
