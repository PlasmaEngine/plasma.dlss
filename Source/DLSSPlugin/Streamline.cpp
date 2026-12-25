#include <DLSSPlugin/DLSSPluginPCH.h>

#include <DLSSPlugin/Streamline.h>
#include <DLSSPlugin/StreamlineLoader.h>
#include <Foundation/Algorithm/HashingUtils.h>
#include <Foundation/Basics/Platform/Win/IncludeWindows.h>
#include <Foundation/Configuration/Startup.h>
#include <Foundation/Strings/StringConversion.h>
#include <Foundation/Threading/Lock.h>
#include <Foundation/Threading/Mutex.h>
#include <Foundation/Utilities/CommandLineUtils.h>
#include <RendererCore/FrameGeneration/FrameGeneration.h>
#include <RendererFoundation/Device/NativeHooks.h>
#include <RendererFoundation/Device/NativeHooksVulkan.h>

#include <d3d12.h>
#include <dxgi1_6.h>

// Only the Vulkan types: functions come from the device or, for the swap chain, from Streamline's interposer.
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include <sl_helpers_vk.h>

namespace
{
  // Identifies the engine to Streamline. NVIDIA issues ids to shipping titles; this one stands for the engine itself.
  constexpr const char* s_szProjectId = "69a72dfc-5690-492c-9e00-3077d5e947b2";

  // Every feature the plugin uses. Streamline loads their plugins (sl.<feature>.dll) from the plugin's directory.
  const sl::Feature s_Features[] = {sl::kFeatureDLSS, sl::kFeatureDLSS_G, sl::kFeatureDLSS_RR, sl::kFeatureReflex, sl::kFeaturePCL};

  bool s_bInitialized = false;
  void* s_pD3DDevice = nullptr;

  /// Streamline runs on one graphics API, chosen at slInit from the -renderer command line option.
  bool s_bVulkan = false;
  void* s_pVkDevice = nullptr;
  void* s_pVkPhysicalDevice = nullptr;
  plUInt8 s_AdapterLuid[sizeof(LUID)] = {};
  bool s_bHasAdapterLuid = false;

  plMutex s_Mutex;

  struct TokenEntry
  {
    plUInt64 m_uiFrameId = plUInt64(-1);
    sl::FrameToken* m_pToken = nullptr;
  };
  TokenEntry s_Tokens[8];
  plUInt64 s_uiConstantsFrameId = plUInt64(-1);
  plUInt64 s_uiSceneInputsFrameId = plUInt64(-1);

  /// plPlugin may load the plugin from a copy at "<plugin dir>/loaded/<N>/", so the original stays writable. The copy
  /// folder holds the plugin alone; this returns the plugin directory above it.
  void SkipPluginCopyDirectory(plStringBuilder& inout_sDir)
  {
    plStringBuilder sDir = inout_sDir;
    sDir.MakeCleanPath();
    sDir.Trim(nullptr, "/");

    const plStringView sCopyNumber = sDir.GetFileName();
    if (sCopyNumber.IsEmpty())
      return;

    for (const char* szChar = sCopyNumber.GetStartPointer(); szChar < sCopyNumber.GetEndPointer(); ++szChar)
    {
      if (*szChar < '0' || *szChar > '9')
        return;
    }

    sDir.PathParentDirectory();
    sDir.Trim(nullptr, "/");
    if (!sDir.GetFileName().IsEqual_NoCase("loaded"))
      return;

    sDir.PathParentDirectory();
    inout_sDir = sDir;
  }

  /// The directory the plugin is installed in; the Streamline binaries are next to it.
  plStringBuilder GetPluginDirectory()
  {
    HMODULE hSelf = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(&GetPluginDirectory), &hSelf);

    wchar_t szPath[MAX_PATH] = {};
    GetModuleFileNameW(hSelf, szPath, MAX_PATH);

    plStringBuilder sPath = plStringUtf8(szPath).GetData();
    sPath.PathParentDirectory();
    SkipPluginCopyDirectory(sPath);
    return sPath;
  }

  /// How often one place in Streamline's code may write to the engine's log.
  constexpr plUInt32 s_uiMessagesPerPlace = 3;

  struct MessagePlace
  {
    plUInt64 m_uiHash = 0;
    plUInt32 m_uiCount = 0;
  };
  MessagePlace s_MessagePlaces[64];

  // Streamline calls LogCallback on threads of its own.
  plMutex s_MessageMutex;

  /// Returns how often Streamline has logged from the place that this message comes from, up to one more than
  /// s_uiMessagesPerPlace. A message is "[time][streamline][warn][thread][run time]file.cpp:163[function] text", and its
  /// place is "file.cpp:163[function". The text itself can hold pointers that change.
  plUInt32 CountMessage(plStringView sMessage)
  {
    while (sMessage.StartsWith("["))
    {
      const char* szGroupEnd = sMessage.FindSubString("]");
      if (szGroupEnd == nullptr)
        break;
      sMessage.SetStartPosition(szGroupEnd + 1);
    }

    if (const char* szPlaceEnd = sMessage.FindSubString("]"))
      sMessage = plStringView(sMessage.GetStartPointer(), szPlaceEnd);

    const plUInt64 uiHash = plHashingUtils::xxHash64(sMessage.GetStartPointer(), sMessage.GetElementCount());

    PL_LOCK(s_MessageMutex);
    for (MessagePlace& place : s_MessagePlaces)
    {
      if (place.m_uiCount == 0)
        place.m_uiHash = uiHash;

      if (place.m_uiHash == uiHash)
      {
        place.m_uiCount = plMath::Min(place.m_uiCount + 1, s_uiMessagesPerPlace + 1);
        return place.m_uiCount;
      }
    }
    return 1;
  }

  /// Streamline repeats a warning in every frame while its cause lasts. A second 3D view in the editor is one: Streamline
  /// follows a single swap chain and warns at each present of the others. PL_STREAMLINE_LOG keeps every message.
  void LogCallback(sl::LogType type, const char* szMessage)
  {
    plStringBuilder sMessage = szMessage;
    sMessage.Trim("\r\n ");

    if (type == sl::LogType::eError || type == sl::LogType::eWarn)
    {
      const plUInt32 uiCount = CountMessage(sMessage);
      if (uiCount > s_uiMessagesPerPlace)
        return;
      if (uiCount == s_uiMessagesPerPlace)
        sMessage.Append(" (further messages from this place are left out)");
    }

    switch (type)
    {
      case sl::LogType::eError:
        plLog::Error("Streamline: {}", sMessage);
        break;
      case sl::LogType::eWarn:
        plLog::Warning("Streamline: {}", sMessage);
        break;
      default:
        plLog::Debug("Streamline: {}", sMessage);
        break;
    }
  }

  /// Hands the D3D12 device to Streamline, once. Streamline needs it before any of its proxies is used, so this runs from
  /// the device upgrade hook when the plugin was loaded before the device, and after device creation otherwise. Only
  /// NVIDIA adapters: elsewhere Streamline stays unused and wraps nothing.
  bool SetDevice(ID3D12Device* pDevice)
  {
    if (s_pD3DDevice != nullptr)
      return s_pD3DDevice == pDevice;
    if (pDevice == nullptr || !s_bInitialized)
      return false;

    const LUID luid = pDevice->GetAdapterLuid();

    UINT uiVendorId = 0;
    IDXGIFactory4* pFactory = nullptr;
    if (SUCCEEDED(CreateDXGIFactory2(0, IID_PPV_ARGS(&pFactory))))
    {
      IDXGIAdapter1* pAdapter = nullptr;
      if (SUCCEEDED(pFactory->EnumAdapterByLuid(luid, IID_PPV_ARGS(&pAdapter))))
      {
        DXGI_ADAPTER_DESC1 desc = {};
        if (SUCCEEDED(pAdapter->GetDesc1(&desc)))
          uiVendorId = desc.VendorId;
        pAdapter->Release();
      }
      pFactory->Release();
    }

    if (uiVendorId != 0x10DE)
    {
      plLog::Info("DLSS: the GPU is not an NVIDIA GPU; DLSS, DLSS Frame Generation, DLSS Ray Reconstruction and Reflex are unavailable.");
      return false;
    }

    const sl::Result res = slSetD3DDevice(pDevice);
    if (res != sl::Result::eOk)
    {
      plStreamline::LogResult(res, "slSetD3DDevice");
      return false;
    }

    s_pD3DDevice = pDevice;
    plMemoryUtils::Copy(s_AdapterLuid, reinterpret_cast<const plUInt8*>(&luid), sizeof(LUID));
    s_bHasAdapterLuid = true;
    return true;
  }

  class plStreamlineVulkanHook;
  plStreamlineVulkanHook* s_pVulkanHook = nullptr;
  plGALVulkanHookQueues GetVulkanHookQueues();

  /// Hands the Vulkan device to Streamline, once, right after the engine created it. The queues Streamline asked for in
  /// the device requirements start where the hook's slice of the extra queues starts. Only NVIDIA devices.
  bool SetVulkanDevice(const plGALVulkanDeviceInfo& info)
  {
    if (s_pVkDevice != nullptr)
      return s_pVkDevice == info.m_pDevice;
    if (!s_bInitialized || !s_bVulkan)
      return false;

    if (info.m_uiVendorId != 0x10DE)
    {
      plLog::Info("DLSS: the GPU is not an NVIDIA GPU; DLSS, DLSS Frame Generation, DLSS Ray Reconstruction and Reflex are unavailable.");
      return false;
    }

    const plGALVulkanHookQueues queues = GetVulkanHookQueues();

    sl::VulkanInfo vulkanInfo;
    vulkanInfo.device = static_cast<VkDevice>(info.m_pDevice);
    vulkanInfo.instance = static_cast<VkInstance>(info.m_pInstance);
    vulkanInfo.physicalDevice = static_cast<VkPhysicalDevice>(info.m_pPhysicalDevice);
    vulkanInfo.graphicsQueueFamily = queues.m_uiGraphicsQueueFamily;
    vulkanInfo.graphicsQueueIndex = queues.m_uiGraphicsQueueIndex;
    vulkanInfo.computeQueueFamily = queues.m_uiComputeQueueFamily;
    vulkanInfo.computeQueueIndex = queues.m_uiComputeQueueIndex;
    // No optical flow queue: DLSS-G runs optical flow in its interop mode.
    vulkanInfo.useNativeOpticalFlowMode = false;

    const sl::Result res = slSetVulkanInfo(vulkanInfo);
    if (res != sl::Result::eOk)
    {
      plStreamline::LogResult(res, "slSetVulkanInfo");
      return false;
    }

    if (queues.m_uiGraphicsQueueCount + queues.m_uiComputeQueueCount == 0)
      plLog::Warning("DLSS: the Vulkan device was created before the DLSS plugin was loaded, so Streamline has no queues of its own. DLSS Frame Generation may be unavailable; load the plugin before the device (a required plugin of the project).");

    s_pVkDevice = info.m_pDevice;
    s_pVkPhysicalDevice = info.m_pPhysicalDevice;
    return true;
  }

  void SetDevice(plGALDevice& ref_device)
  {
    const plGALNativeDevice native = ref_device.GetNativeDevice();
    if (native.m_Api == plGALNativeApi::D3D12)
      SetDevice(static_cast<ID3D12Device*>(native.m_pDevice));
    else if (native.m_Api == plGALNativeApi::Vulkan)
    {
      if (const plGALVulkanDeviceInfo* pInfo = plGALVulkanNativeHooks::GetDeviceInfo())
        SetVulkanDevice(*pInfo);
    }
  }

  void ShutdownRuntime()
  {
    if (!s_bInitialized)
      return;

    {
      PL_LOCK(s_Mutex);
      for (TokenEntry& entry : s_Tokens)
        entry = TokenEntry();
      s_uiConstantsFrameId = plUInt64(-1);
    }

    plStreamline::LogResult(slShutdown(), "slShutdown");
    s_bInitialized = false;
    s_pD3DDevice = nullptr;
    s_pVkDevice = nullptr;
    s_pVkPhysicalDevice = nullptr;
    s_bHasAdapterLuid = false;
  }

  void DeviceEventHandler(const plGALDeviceEvent& e)
  {
    if (e.m_pDevice != plGALDevice::GetDefaultDevice() || !s_bInitialized)
      return;

    if (e.m_Type == plGALDeviceEvent::AfterInit)
    {
      SetDevice(*e.m_pDevice);
    }
    else if (e.m_Type == plGALDeviceEvent::BeforeShutdown)
    {
      // The engine's registries destroyed the backends (and with them every Streamline resource) on this event
      // already; Streamline itself has to be gone before the device.
      ShutdownRuntime();
    }
  }

  /// Whether Streamline may wrap a game window's swap chain: not in the editor, and not under another vendor's frame
  /// generation swap chain. The registry re-creates the swap chain when that backend is turned off.
  bool MayWrapSwapChain()
  {
    if (!plStreamline::IsReady() || !plFrameGenerationRegistry::IsAllowedInApplication())
      return false;

    if (plFrameGenerationBackend* pActive = plFrameGenerationRegistry::GetActiveBackend())
    {
      if (!pActive->GetName().IsEqual_NoCase("DLSS") && plFrameGenerationRegistry::GetCapabilities(pActive).m_bReplacesSwapChain)
        return false;
    }
    return true;
  }

  /// Lets Streamline see the command queues being created and wrap the swap chain of game windows. With Streamline's
  /// proxy swap chain, DLSS Frame Generation presents its frames and Reflex measures the present.
  class plStreamlineNativeHook : public plGALNativeHook
  {
  public:
    virtual plStringView GetName() const override { return "Streamline"; }

    virtual void* UpgradeDevice(plGALNativeApi::Enum api, void* pNativeDevice) override
    {
      // Streamline must know the device before its proxies are used, and only wraps NVIDIA devices.
      if (api != plGALNativeApi::D3D12 || !SetDevice(static_cast<ID3D12Device*>(pNativeDevice)))
        return nullptr;

      // The proxy device hands out proxy command queues, which only work under Streamline's proxy swap chain. Where
      // frame generation is not allowed (the editor) the swap chains stay native, and presenting one through a proxy
      // queue crashes. Super resolution and ray reconstruction need neither proxy.
      if (!plFrameGenerationRegistry::IsAllowedInApplication())
        return nullptr;

      // PL_STREAMLINE_NO_DEVICE_PROXY=1 creates the queues on the native device, for integration problems.
      if (GetEnvironmentVariableW(L"PL_STREAMLINE_NO_DEVICE_PROXY", nullptr, 0) > 0)
        return nullptr;

      // The proxy takes its own reference to the device; the engine releases the proxy with the device.
      void* pProxy = pNativeDevice;
      if (slUpgradeInterface(&pProxy) != sl::Result::eOk || pProxy == pNativeDevice)
        return nullptr;
      return pProxy;
    }

    virtual void* UpgradeFactory(plGALNativeApi::Enum api, void* pFactory, const plGALNativeSwapChainCreateInfo& info) override
    {
      PL_IGNORE_UNUSED(info);

      // Only game windows, and not under another vendor's frame generation swap chain.
      if (api != plGALNativeApi::D3D12 || !MayWrapSwapChain())
        return nullptr;

      void* pProxy = pFactory;
      if (slUpgradeInterface(&pProxy) != sl::Result::eOk || pProxy == pFactory)
        return nullptr;
      return pProxy;
    }
  };

  plStreamlineNativeHook* s_pHook = nullptr;

  /// The Vulkan side of manual hooking: asks for what the Streamline features need while the engine creates the instance
  /// and device, hands the device to Streamline, and creates game window swap chains through Streamline's proxies so
  /// DLSS Frame Generation presents its frames and Reflex measures the present.
  class plStreamlineVulkanHook : public plGALVulkanNativeHook
  {
  public:
    virtual plStringView GetName() const override { return "Streamline"; }

    virtual void GetInstanceRequirements(plGALVulkanInstanceRequirements& inout_requirements) override
    {
      for (sl::Feature feature : s_Features)
      {
        sl::FeatureRequirements reqs;
        if (slGetFeatureRequirements(feature, reqs) != sl::Result::eOk)
          continue;

        for (uint32_t i = 0; i < reqs.vkNumInstanceExtensions; ++i)
          inout_requirements.m_Extensions.PushBack(reqs.vkInstanceExtensions[i]);
      }

      // Streamline's Vulkan path is written against Vulkan 1.3.
      inout_requirements.m_uiMinApiVersion = VK_API_VERSION_1_3;
    }

    virtual void GetDeviceRequirements(const plGALVulkanPhysicalDeviceInfo& info, plGALVulkanDeviceRequirements& inout_requirements) override
    {
      if (info.m_uiVendorId != 0x10DE)
        return;

      for (sl::Feature feature : s_Features)
      {
        sl::FeatureRequirements reqs;
        if (slGetFeatureRequirements(feature, reqs) != sl::Result::eOk)
          continue;

        for (uint32_t i = 0; i < reqs.vkNumDeviceExtensions; ++i)
          inout_requirements.m_Extensions.PushBack(reqs.vkDeviceExtensions[i]);

        inout_requirements.m_uiExtraGraphicsQueues += reqs.vkNumGraphicsQueuesRequired;
        inout_requirements.m_uiExtraComputeQueues += reqs.vkNumComputeQueuesRequired;

        const VkPhysicalDeviceVulkan12Features features12 = sl::getVkPhysicalDeviceVulkan12Features(reqs.vkNumFeatures12, reqs.vkFeatures12);
        const VkPhysicalDeviceVulkan13Features features13 = sl::getVkPhysicalDeviceVulkan13Features(reqs.vkNumFeatures13, reqs.vkFeatures13);
        MergeFeatures(inout_requirements.m_pFeatures, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &features12, sizeof(features12));
        MergeFeatures(inout_requirements.m_pFeatures, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, &features13, sizeof(features13));
      }
    }

    virtual void OnDeviceCreated(const plGALVulkanDeviceInfo& info) override
    {
      SetVulkanDevice(info);

      VkDevice device = static_cast<VkDevice>(info.m_pDevice);
      auto pfnGetDeviceProcAddr = reinterpret_cast<PFN_vkGetDeviceProcAddr>(plStreamlineLoader::GetInterposerProcAddress("vkGetDeviceProcAddr"));
      if (s_pVkDevice == nullptr || pfnGetDeviceProcAddr == nullptr)
        return;

      // Streamline's proxies: they return the driver's function for everything Streamline does not intercept.
      m_pfnCreateSwapchain = reinterpret_cast<PFN_vkCreateSwapchainKHR>(pfnGetDeviceProcAddr(device, "vkCreateSwapchainKHR"));
      m_Functions.m_pfnDestroySwapchainKHR = reinterpret_cast<void*>(pfnGetDeviceProcAddr(device, "vkDestroySwapchainKHR"));
      m_Functions.m_pfnGetSwapchainImagesKHR = reinterpret_cast<void*>(pfnGetDeviceProcAddr(device, "vkGetSwapchainImagesKHR"));
      m_Functions.m_pfnAcquireNextImageKHR = reinterpret_cast<void*>(pfnGetDeviceProcAddr(device, "vkAcquireNextImageKHR"));
      m_Functions.m_pfnQueuePresentKHR = reinterpret_cast<void*>(pfnGetDeviceProcAddr(device, "vkQueuePresentKHR"));
      m_pfnDeviceWaitIdle = reinterpret_cast<PFN_vkDeviceWaitIdle>(pfnGetDeviceProcAddr(device, "vkDeviceWaitIdle"));
    }

    virtual void OnDeviceDestroying(const plGALVulkanDeviceInfo& info) override
    {
      PL_IGNORE_UNUSED(info);
      m_pfnCreateSwapchain = nullptr;
      m_pfnDeviceWaitIdle = nullptr;
      m_Functions = {};
    }

    virtual bool CreateSwapChain(const plGALVulkanSwapChainCreateInfo& info, plGALVulkanSwapChainFunctions& inout_functions, void*& out_pSwapChain) override
    {
      if (m_pfnCreateSwapchain == nullptr || m_Functions.m_pfnQueuePresentKHR == nullptr || info.m_pDevice == nullptr || !MayWrapSwapChain())
        return false;

      VkSwapchainKHR swapChain = VK_NULL_HANDLE;
      const VkResult result = m_pfnCreateSwapchain(static_cast<VkDevice>(info.m_pDevice->m_pDevice), static_cast<const VkSwapchainCreateInfoKHR*>(info.m_pCreateInfo), nullptr, &swapChain);
      if (result != VK_SUCCESS || swapChain == VK_NULL_HANDLE)
      {
        plLog::Warning("DLSS: Streamline could not create the window's swap chain (VkResult {}); the window presents without it.", static_cast<plInt32>(result));
        return false;
      }

      inout_functions.m_pfnDestroySwapchainKHR = m_Functions.m_pfnDestroySwapchainKHR;
      inout_functions.m_pfnGetSwapchainImagesKHR = m_Functions.m_pfnGetSwapchainImagesKHR;
      inout_functions.m_pfnAcquireNextImageKHR = m_Functions.m_pfnAcquireNextImageKHR;
      inout_functions.m_pfnQueuePresentKHR = m_Functions.m_pfnQueuePresentKHR;
      out_pSwapChain = swapChain;
      m_SwapChain = swapChain;
      return true;
    }

    virtual void OnSwapChainDestroying(plGALSwapChain* pSwapChain, void* pNativeSwapChain) override
    {
      PL_IGNORE_UNUSED(pSwapChain);

      // Streamline intercepts vkDeviceWaitIdle to drain the frames it still presents.
      if (static_cast<VkSwapchainKHR>(pNativeSwapChain) == m_SwapChain && m_pfnDeviceWaitIdle != nullptr && s_pVkDevice != nullptr)
        m_pfnDeviceWaitIdle(static_cast<VkDevice>(s_pVkDevice));
      if (static_cast<VkSwapchainKHR>(pNativeSwapChain) == m_SwapChain)
        m_SwapChain = VK_NULL_HANDLE;
    }

  private:
    /// ORs the VkBool32 features of a Vulkan 1.2 or 1.3 structure into the structure of the same type in the chain.
    static void MergeFeatures(void* pChain, VkStructureType type, const void* pSource, size_t uiSize)
    {
      for (VkBaseOutStructure* pStruct = static_cast<VkBaseOutStructure*>(pChain); pStruct != nullptr; pStruct = pStruct->pNext)
      {
        if (pStruct->sType != type)
          continue;

        const size_t uiHeader = sizeof(VkBaseOutStructure);
        VkBool32* pTarget = reinterpret_cast<VkBool32*>(reinterpret_cast<plUInt8*>(pStruct) + uiHeader);
        const VkBool32* pFrom = reinterpret_cast<const VkBool32*>(static_cast<const plUInt8*>(pSource) + uiHeader);
        for (size_t i = 0; i < (uiSize - uiHeader) / sizeof(VkBool32); ++i)
        {
          if (pFrom[i] == VK_TRUE)
            pTarget[i] = VK_TRUE;
        }
        return;
      }
    }

    PFN_vkCreateSwapchainKHR m_pfnCreateSwapchain = nullptr;
    PFN_vkDeviceWaitIdle m_pfnDeviceWaitIdle = nullptr;
    plGALVulkanSwapChainFunctions m_Functions;
    VkSwapchainKHR m_SwapChain = VK_NULL_HANDLE;
  };

  plGALVulkanHookQueues GetVulkanHookQueues()
  {
    return plGALVulkanNativeHooks::GetHookQueues(s_pVulkanHook);
  }
} // namespace

// clang-format off
PL_BEGIN_SUBSYSTEM_DECLARATION(DLSSPlugin, Streamline)
  BEGIN_SUBSYSTEM_DEPENDENCIES
    "Foundation",
    "Core"
  END_SUBSYSTEM_DEPENDENCIES

  ON_CORESYSTEMS_STARTUP
  {
    plStreamline::Startup();
  }

  ON_CORESYSTEMS_SHUTDOWN
  {
    plStreamline::Shutdown();
  }
PL_END_SUBSYSTEM_DECLARATION;
// clang-format on

void plStreamline::Startup()
{
  if (s_pHook != nullptr)
    return;

  // The hook exists even when Streamline cannot load: it then upgrades nothing.
  s_pHook = PL_DEFAULT_NEW(plStreamlineNativeHook);
  plGALDevice::s_Events.AddEventHandler(DeviceEventHandler);

  // Streamline is initialized for one graphics API. Applications pick theirs with -renderer (D3D12 by default on Windows).
  s_bVulkan = plCommandLineUtils::GetGlobalInstance()->GetStringOption("-renderer", 0, "DX12").IsEqual_NoCase("Vulkan");

  const plStringBuilder sPluginDir = GetPluginDirectory();
  if (plStreamlineLoader::Load(sPluginDir).Failed())
    return;

  plStringWChar sPluginDirW(sPluginDir);
  const wchar_t* pluginPaths[] = {sPluginDirW.GetData()};

  sl::Preferences prefs;
  prefs.showConsole = false;
  prefs.logLevel = sl::LogLevel::eDefault;
  prefs.logMessageCallback = &LogCallback;

  // PL_STREAMLINE_LOG=<folder> writes Streamline's verbose log there, for integration problems.
  plStringWChar sLogDirW;
  {
    wchar_t szLogDir[MAX_PATH] = {};
    if (GetEnvironmentVariableW(L"PL_STREAMLINE_LOG", szLogDir, MAX_PATH) > 0)
    {
      sLogDirW = szLogDir;
      prefs.pathToLogsAndData = sLogDirW.GetData();
      prefs.logLevel = sl::LogLevel::eVerbose;
    }
  }
  prefs.pathsToPlugins = pluginPaths;
  prefs.numPathsToPlugins = 1;
  // Manual hooking: the engine routes queue and swap chain creation through the hook instead of Streamline
  // intercepting every D3D call. No over-the-air updates: the runtime next to the plugin is the one that runs.
  prefs.flags = sl::PreferenceFlags::eDisableCLStateTracking | sl::PreferenceFlags::eUseManualHooking | sl::PreferenceFlags::eUseFrameBasedResourceTagging;
  prefs.featuresToLoad = s_Features;
  prefs.numFeaturesToLoad = PL_ARRAY_SIZE(s_Features);
  prefs.engine = sl::EngineType::eCustom;
  prefs.engineVersion = "0.12";
  prefs.projectId = s_szProjectId;
  prefs.renderAPI = s_bVulkan ? sl::RenderAPI::eVulkan : sl::RenderAPI::eD3D12;

  const sl::Result res = slInit(prefs, sl::kSDKVersion);
  if (res != sl::Result::eOk)
  {
    LogResult(res, "slInit");
    plStreamlineLoader::Unload();
    return;
  }

  s_bInitialized = true;
  plLog::Info("DLSS: Streamline initialized for {}.", s_bVulkan ? "Vulkan" : "D3D12");

  // The Vulkan hook has to exist before the engine creates the instance and device.
  if (s_bVulkan)
    s_pVulkanHook = PL_DEFAULT_NEW(plStreamlineVulkanHook);

  // Plugins loaded after the device was created still get it; only the queue hook is missed then.
  if (plGALDevice* pDevice = plGALDevice::GetDefaultDevice())
  {
    plLog::Warning("DLSS: the graphics device already exists, so Streamline could not see its command queues being created. DLSS Frame Generation may be unavailable; load the plugin before the device (a required plugin of the project).");
    SetDevice(*pDevice);
  }
}

void plStreamline::Shutdown()
{
  ShutdownRuntime();

  if (s_pVulkanHook != nullptr)
    PL_DEFAULT_DELETE(s_pVulkanHook);

  if (s_pHook != nullptr)
  {
    plGALDevice::s_Events.RemoveEventHandler(DeviceEventHandler);
    PL_DEFAULT_DELETE(s_pHook);
  }

  plStreamlineLoader::Unload();
}

bool plStreamline::IsReady()
{
  return s_bInitialized && (s_pD3DDevice != nullptr || s_pVkDevice != nullptr);
}

bool plStreamline::IsVulkan()
{
  return s_bVulkan;
}

void* plStreamline::GetD3DDevice()
{
  return s_pD3DDevice;
}

bool plStreamline::IsFeatureSupported(sl::Feature feature)
{
  if (!IsReady())
    return false;

  sl::AdapterInfo adapter;
  if (s_pVkPhysicalDevice != nullptr)
  {
    adapter.vkPhysicalDevice = s_pVkPhysicalDevice;
  }
  else if (s_bHasAdapterLuid)
  {
    adapter.deviceLUID = s_AdapterLuid;
    adapter.deviceLUIDSizeInBytes = sizeof(LUID);
  }

  const sl::Result res = slIsFeatureSupported(feature, adapter);
  if (res != sl::Result::eOk)
  {
    plLog::Info("DLSS: Streamline feature {} is not supported ({}).", feature, static_cast<plUInt32>(res));
    return false;
  }
  return true;
}

const sl::FrameToken* plStreamline::GetFrameToken(plUInt64 uiFrameId)
{
  if (!IsReady())
    return nullptr;

  PL_LOCK(s_Mutex);

  TokenEntry& entry = s_Tokens[uiFrameId % PL_ARRAY_SIZE(s_Tokens)];
  if (entry.m_uiFrameId != uiFrameId || entry.m_pToken == nullptr)
  {
    const uint32_t uiIndex = static_cast<uint32_t>(uiFrameId);
    sl::FrameToken* pToken = nullptr;
    if (slGetNewFrameToken(pToken, &uiIndex) != sl::Result::eOk)
      return nullptr;

    entry.m_uiFrameId = uiFrameId;
    entry.m_pToken = pToken;
  }
  return entry.m_pToken;
}

void plStreamline::SetConstants(plUInt64 uiFrameId, const sl::Constants& constants)
{
  const sl::FrameToken* pToken = GetFrameToken(uiFrameId);
  if (pToken == nullptr)
    return;

  {
    PL_LOCK(s_Mutex);
    if (s_uiConstantsFrameId == uiFrameId)
      return;
    s_uiConstantsFrameId = uiFrameId;
  }

  LogResult(slSetConstants(constants, *pToken, sl::ViewportHandle(s_uiViewport)), "slSetConstants");
}

void plStreamline::Tag(plUInt64 uiFrameId, const sl::ResourceTag* pTags, plUInt32 uiNumTags, void* pCommandList)
{
  const sl::FrameToken* pToken = GetFrameToken(uiFrameId);
  if (pToken == nullptr)
    return;

  LogResult(slSetTagForFrame(*pToken, sl::ViewportHandle(s_uiViewport), pTags, uiNumTags, pCommandList), "slSetTagForFrame");
}

void plStreamline::MarkSceneInputsTagged(plUInt64 uiFrameId)
{
  PL_LOCK(s_Mutex);
  s_uiSceneInputsFrameId = uiFrameId;
}

bool plStreamline::AreSceneInputsTagged(plUInt64 uiFrameId)
{
  PL_LOCK(s_Mutex);
  return s_uiSceneInputsFrameId == uiFrameId;
}

sl::float4x4 plStreamline::ToSL(const plMat4& m)
{
  // Streamline's matrices are row major for row vectors (v * M); the engine's are column vectors (M * v) stored column
  // major. Both are the same 16 floats in memory.
  sl::float4x4 result;
  plMemoryUtils::Copy(reinterpret_cast<float*>(&result), m.m_fElementsCM, 16);
  return result;
}

void plStreamline::FillCameraConstants(sl::Constants& out_constants, const plMat4& viewToClip, const plMat4& clipToView, const plMat4& clipToPrevClip, const plMat4& prevClipToClip, const plVec3& vCameraPos, const plVec3& vForward, const plVec3& vRight, const plVec3& vUp)
{
  out_constants.cameraViewToClip = ToSL(viewToClip);
  out_constants.clipToCameraView = ToSL(clipToView);
  out_constants.clipToPrevClip = ToSL(clipToPrevClip);
  out_constants.prevClipToClip = ToSL(prevClipToClip);
  out_constants.cameraPos = sl::float3(vCameraPos.x, vCameraPos.y, vCameraPos.z);
  out_constants.cameraFwd = sl::float3(vForward.x, vForward.y, vForward.z);
  out_constants.cameraRight = sl::float3(vRight.x, vRight.y, vRight.z);
  out_constants.cameraUp = sl::float3(vUp.x, vUp.y, vUp.z);
}

sl::Constants plStreamline::MakeDefaultConstants(const plVec2& vJitterPixels, bool bReset, float fNear, float fFar, float fFovY, float fAspect)
{
  sl::Constants constants;
  const plMat4 identity = plMat4::MakeIdentity();
  constants.cameraViewToClip = ToSL(identity);
  constants.clipToCameraView = ToSL(identity);
  constants.clipToLensClip = ToSL(identity);
  constants.clipToPrevClip = ToSL(identity);
  constants.prevClipToClip = ToSL(identity);
  constants.cameraPos = sl::float3(0, 0, 0);
  constants.cameraFwd = sl::float3(1, 0, 0);
  constants.cameraRight = sl::float3(0, 1, 0);
  constants.cameraUp = sl::float3(0, 0, 1);
  constants.cameraPinholeOffset = sl::float2(0, 0);

  constants.jitterOffset = sl::float2(vJitterPixels.x, vJitterPixels.y);
  // The engine's velocity is current minus previous in UV units; Streamline wants previous minus current, normalized.
  constants.mvecScale = sl::float2(-1.0f, -1.0f);
  constants.cameraNear = fNear;
  constants.cameraFar = fFar;
  constants.cameraFOV = fFovY;
  constants.cameraAspectRatio = fAspect;
  constants.depthInverted = sl::Boolean::eFalse;
  constants.cameraMotionIncluded = sl::Boolean::eTrue;
  constants.motionVectors3D = sl::Boolean::eFalse;
  constants.reset = bReset ? sl::Boolean::eTrue : sl::Boolean::eFalse;
  constants.orthographicProjection = sl::Boolean::eFalse;
  constants.motionVectorsDilated = sl::Boolean::eFalse;
  constants.motionVectorsJittered = sl::Boolean::eFalse;
  return constants;
}

sl::Resource plStreamline::MakeResource(plGALDevice& ref_device, plGALTextureHandle hTexture, bool bUnorderedAccess)
{
  plGALNativeTexture texture;
  if (hTexture.IsInvalidated() || ref_device.GetNativeTexture(hTexture, texture).Failed())
    return sl::Resource(sl::ResourceType::eTex2d, nullptr, 0);

  if (s_pVkDevice != nullptr)
  {
    // Vulkan has no way to query an image's description, so Streamline is given all of it, with the layout the render
    // graph leaves the texture in.
    plGALNativeTextureDetails details;
    if (ref_device.GetNativeTextureDetails(hTexture, 0, details).Failed())
      return sl::Resource(sl::ResourceType::eTex2d, nullptr, 0);

    sl::Resource resource(sl::ResourceType::eTex2d, texture.m_pResource, details.m_pMemory, details.m_pView, bUnorderedAccess ? details.m_uiUnorderedAccessLayout : details.m_uiShaderReadLayout);
    resource.width = texture.m_uiWidth;
    resource.height = texture.m_uiHeight;
    resource.nativeFormat = texture.m_uiNativeFormat;
    resource.mipLevels = texture.m_uiMipLevels;
    resource.arrayLayers = texture.m_uiArraySize;
    resource.flags = details.m_uiCreateFlags;
    resource.usage = details.m_uiUsage;
    return resource;
  }

  // The render graph left inputs in the compute shader read state and outputs in unordered access.
  const uint32_t uiState = bUnorderedAccess ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
  return sl::Resource(sl::ResourceType::eTex2d, texture.m_pResource, uiState);
}

void plStreamline::LogResult(sl::Result res, const char* szWhat)
{
  if (res == sl::Result::eOk)
    return;

  // Per-frame calls fail the same way every frame; one line per call site and result is enough.
  static plHybridArray<plUInt64, 16> s_Logged;
  const plUInt64 uiKey = (reinterpret_cast<plUInt64>(szWhat) << 8) ^ static_cast<plUInt64>(res);
  {
    PL_LOCK(s_Mutex);
    if (s_Logged.Contains(uiKey))
      return;
    s_Logged.PushBack(uiKey);
  }

  plLog::Warning("DLSS: {} failed (Streamline result {}).", szWhat, static_cast<plUInt32>(res));
}

PL_STATICLINK_FILE(DLSSPlugin, DLSSPlugin_Streamline);
