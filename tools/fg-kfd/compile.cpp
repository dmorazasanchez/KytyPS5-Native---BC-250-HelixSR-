
#include <vulkan/vulkan.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include <string>
#include <fstream>
#include <sstream>
#include <iostream>

static VkDescriptorType parse_type(const std::string& t) {
    if (t == "cbv") return VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    if (t == "srv_texture") return VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
    if (t == "uav_texture") return VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    if (t == "srv_buffer") return VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    if (t == "uav_buffer") return VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    if (t == "sampler") return VK_DESCRIPTOR_TYPE_SAMPLER;
    return VK_DESCRIPTOR_TYPE_MAX_ENUM;
}

int main() {
    VkApplicationInfo ai{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    ai.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &ai;
    VkInstance inst;
    if (vkCreateInstance(&ici, nullptr, &inst) != VK_SUCCESS) return 1;
    uint32_t n = 0; vkEnumeratePhysicalDevices(inst, &n, nullptr);
    std::vector<VkPhysicalDevice> pds(n); vkEnumeratePhysicalDevices(inst, &n, pds.data());
    if (!n) return 1;
    VkPhysicalDevice pd = pds[0];
    VkPhysicalDeviceProperties props{};
    vkGetPhysicalDeviceProperties(pd,&props);
    fprintf(stderr,"%s\n",props.deviceName);
    if(props.vendorID != 0x1002) return 1;

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qci.queueFamilyIndex = 0; qci.queueCount = 1; qci.pQueuePriorities = &prio;

    VkPhysicalDeviceDescriptorBufferFeaturesEXT dbf{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_BUFFER_FEATURES_EXT};
    dbf.descriptorBuffer = VK_TRUE;
    VkPhysicalDevicePipelineExecutablePropertiesFeaturesKHR pepf{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_EXECUTABLE_PROPERTIES_FEATURES_KHR};
    pepf.pipelineExecutableInfo = VK_TRUE; pepf.pNext = &dbf;
    VkPhysicalDeviceVulkan12Features v12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    v12.bufferDeviceAddress = VK_TRUE; v12.shaderFloat16 = VK_TRUE; v12.shaderInt8 = VK_TRUE; v12.pNext = &pepf;
    VkPhysicalDeviceVulkan11Features v11{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES};
    v11.storageBuffer16BitAccess = VK_TRUE; v11.pNext = &v12;
    VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    f2.pNext = &v11; f2.features.shaderInt16 = VK_TRUE;

    const char* dexts[] = {
        VK_EXT_DESCRIPTOR_BUFFER_EXTENSION_NAME,
        VK_KHR_PIPELINE_EXECUTABLE_PROPERTIES_EXTENSION_NAME,
    };
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.pNext = &f2; dci.queueCreateInfoCount = 1; dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = 2; dci.ppEnabledExtensionNames = dexts;
    VkDevice dev;
    if (vkCreateDevice(pd, &dci, nullptr, &dev) != VK_SUCCESS) return 2;

    auto pGetSize = (PFN_vkGetDescriptorSetLayoutSizeEXT)vkGetDeviceProcAddr(dev, "vkGetDescriptorSetLayoutSizeEXT");
    auto pGetExec = (PFN_vkGetPipelineExecutablePropertiesKHR)vkGetDeviceProcAddr(dev, "vkGetPipelineExecutablePropertiesKHR");
    auto pGetStats = (PFN_vkGetPipelineExecutableStatisticsKHR)vkGetDeviceProcAddr(dev, "vkGetPipelineExecutableStatisticsKHR");
    auto pGetIR = (PFN_vkGetPipelineExecutableInternalRepresentationsKHR)vkGetDeviceProcAddr(dev, "vkGetPipelineExecutableInternalRepresentationsKHR");

    std::string line;
    while (std::getline(std::cin, line)) {
        if (line.empty()) continue;
        std::istringstream ss(line);
        std::string spv_path, tok;
        ss >> spv_path;
        std::vector<VkDescriptorSetLayoutBinding> bs;
        while (ss >> tok) {
            auto p1 = tok.find(':'), p2 = tok.rfind(':');
            std::string t = tok.substr(0, p1);
            uint32_t b = std::stoul(tok.substr(p1+1, p2-p1-1));
            uint32_t c = std::stoul(tok.substr(p2+1));
            bs.push_back({b, parse_type(t), c, VK_SHADER_STAGE_COMPUTE_BIT, nullptr});
        }
        std::ifstream f(spv_path, std::ios::binary);
        std::vector<uint8_t> spv((std::istreambuf_iterator<char>(f)), {});

        VkDescriptorSetLayoutCreateInfo dslci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        dslci.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_DESCRIPTOR_BUFFER_BIT_EXT;
        dslci.bindingCount = bs.size(); dslci.pBindings = bs.data();
        VkDescriptorSetLayout dsl;
        vkCreateDescriptorSetLayout(dev, &dslci, nullptr, &dsl);
        VkDeviceSize dsl_sz = 0; pGetSize(dev, dsl, &dsl_sz);

        auto getOffset = (PFN_vkGetDescriptorSetLayoutBindingOffsetEXT)vkGetDeviceProcAddr(dev, "vkGetDescriptorSetLayoutBindingOffsetEXT");
        std::ofstream meta(spv_path+".meta");
        meta << dsl_sz;
        for(auto b:bs){ VkDeviceSize off=0; getOffset(dev,dsl,b.binding,&off);meta<<" "<<off; }
        meta<<"\n";
        VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        plci.setLayoutCount = 1; plci.pSetLayouts = &dsl;
        VkPipelineLayout pl;
        vkCreatePipelineLayout(dev, &plci, nullptr, &pl);

        VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        smci.codeSize = spv.size(); smci.pCode = (const uint32_t*)spv.data();
        VkShaderModule sm;
        vkCreateShaderModule(dev, &smci, nullptr, &sm);

        VkComputePipelineCreateInfo cpci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        cpci.flags = VK_PIPELINE_CREATE_DESCRIPTOR_BUFFER_BIT_EXT |
                     VK_PIPELINE_CREATE_CAPTURE_STATISTICS_BIT_KHR |
                     VK_PIPELINE_CREATE_CAPTURE_INTERNAL_REPRESENTATIONS_BIT_KHR;
        cpci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, sm, "main", nullptr};
        cpci.layout = pl;
        VkPipeline pipe = VK_NULL_HANDLE;
        VkResult r = vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cpci, nullptr, &pipe);
        if (r != VK_SUCCESS) { printf("FAIL %s r=%d\n", spv_path.c_str(), (int)r); continue; }

        VkPipelineInfoKHR pi{VK_STRUCTURE_TYPE_PIPELINE_INFO_KHR, nullptr, pipe};
        uint32_t ex_n = 0; pGetExec(dev, &pi, &ex_n, nullptr);
        std::vector<VkPipelineExecutablePropertiesKHR> exs(ex_n, {VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_PROPERTIES_KHR});
        pGetExec(dev, &pi, &ex_n, exs.data());

        VkPipelineExecutableInfoKHR ei{VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_INFO_KHR, nullptr, pipe, 0};
        uint32_t sn = 0; pGetStats(dev, &ei, &sn, nullptr);
        std::vector<VkPipelineExecutableStatisticKHR> st(sn, {VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_STATISTIC_KHR});
        pGetStats(dev, &ei, &sn, st.data());
        uint64_t sgpr=0, vgpr=0, lds=0, scratch=0, codesz=0;
        for (auto& s : st) {
            if (!strcmp(s.name, "SGPRs")) sgpr = s.value.u64;
            else if (!strcmp(s.name, "VGPRs")) vgpr = s.value.u64;
            else if (!strcmp(s.name, "LDS size")) lds = s.value.u64;
            else if (!strcmp(s.name, "Scratch size")) scratch = s.value.u64;
            else if (!strcmp(s.name, "Code size")) codesz = s.value.u64;
        }

        uint32_t irn = 0; pGetIR(dev, &ei, &irn, nullptr);
        std::vector<VkPipelineExecutableInternalRepresentationKHR> irs(irn, {VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_INTERNAL_REPRESENTATION_KHR});
        pGetIR(dev, &ei, &irn, irs.data());
        std::vector<std::vector<char>> bufs(irn);
        for (uint32_t k = 0; k < irn; k++) { bufs[k].resize(irs[k].dataSize); irs[k].pData = bufs[k].data(); }
        pGetIR(dev, &ei, &irn, irs.data());

        meta<<exs[0].subgroupSize<<" "<<vgpr<<" "<<lds<<" "<<scratch<<" "<<codesz<<"\n";
        for(uint32_t k=0;k<irn;k++){
            if(!irs[k].isText)continue;
            std::ofstream(spv_path+"."+irs[k].name) << bufs[k].data();
        }
        vkDestroyPipeline(dev, pipe, nullptr);
        vkDestroyShaderModule(dev, sm, nullptr);
        vkDestroyPipelineLayout(dev, pl, nullptr);
        vkDestroyDescriptorSetLayout(dev, dsl, nullptr);
    }
    return 0;
}
