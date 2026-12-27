#pragma once

#include "ItemMeshExtractor.h"
#include <RE/Skyrim.h>
#include <d3d11.h>
#include <wrl/client.h>
#include <vector>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <mutex>

namespace OutfitWheeler::Thumbnail
{
    class ItemPreviewRenderer
    {
    public:
        static ItemPreviewRenderer& GetSingleton();

        bool Initialize(ID3D11Device* a_device, ID3D11DeviceContext* a_context = nullptr);
        [[nodiscard]] bool IsInitialized() const { return m_initialized; }

        bool RenderModelToBuffer(const ItemModelData& a_modelData,
                                 bool a_isWeapon,
                                 bool a_isShield,
                                 float a_minRadius,
                                 std::vector<uint8_t>& outRgbaPixels,
                                 uint32_t& outWidth,
                                 uint32_t& outHeight);

        bool RenderItemToBuffer(RE::TESBoundObject* a_item,
                                std::vector<uint8_t>& outRgbaPixels,
                                uint32_t& outWidth,
                                uint32_t& outHeight);

        void EmergencyRestorePipeline();
        void RestoreState(ID3D11DeviceContext* a_context);

        ID3D11ShaderResourceView* GetOrCreateTexture(const std::string& a_texturePath);

    private:
        struct SavedPipelineState
        {
            ID3D11RenderTargetView* prevRTVs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
            ID3D11DepthStencilView* prevDSV{ nullptr };
            ID3D11Buffer* prevVB{ nullptr };
            UINT prevVBStride{ 0 };
            UINT prevVBOffset{ 0 };
            ID3D11Buffer* prevIB{ nullptr };
            DXGI_FORMAT prevIBFormat{ DXGI_FORMAT_UNKNOWN };
            UINT prevIBOffset{ 0 };
            ID3D11BlendState* prevBlendState{ nullptr };
            float prevBlendFactor[4]{ 0.0f, 0.0f, 0.0f, 0.0f };
            UINT prevSampleMask{ 0xFFFFFFFF };
            ID3D11DepthStencilState* prevDSS{ nullptr };
            UINT prevStencilRef{ 0 };
            ID3D11RasterizerState* prevRS{ nullptr };
            ID3D11VertexShader* prevVS{ nullptr };
            ID3D11PixelShader* prevPS{ nullptr };
            ID3D11GeometryShader* prevGS{ nullptr };
            ID3D11HullShader* prevHS{ nullptr };
            ID3D11DomainShader* prevDS{ nullptr };
            ID3D11InputLayout* prevLayout{ nullptr };
            D3D11_PRIMITIVE_TOPOLOGY prevTopology{ D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED };
            ID3D11Buffer* prevVSCB{ nullptr };
            ID3D11Buffer* prevPSCB{ nullptr };
            ID3D11SamplerState* prevSampler{ nullptr };
            ID3D11ShaderResourceView* prevPSResource{ nullptr };
            D3D11_VIEWPORT prevViewports[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
            UINT numViewports{ D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE };
            D3D11_RECT prevScissorRects[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
            UINT numScissorRects{ D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE };
            bool active{ false };

            void Capture(ID3D11DeviceContext* a_ctx);
            void Restore(ID3D11DeviceContext* a_ctx);
        };

        ItemPreviewRenderer() = default;
        ~ItemPreviewRenderer() = default;

        ItemPreviewRenderer(const ItemPreviewRenderer&) = delete;
        ItemPreviewRenderer& operator=(const ItemPreviewRenderer&) = delete;

        std::mutex m_renderMutex;
        bool m_initialized{ false };
        bool m_ownsDevice{ false };
        uint32_t m_width{ 512 };
        uint32_t m_height{ 512 };

        SavedPipelineState m_savedState;

        Microsoft::WRL::ComPtr<ID3D11Device> m_device;
        Microsoft::WRL::ComPtr<ID3D11DeviceContext> m_context;
        Microsoft::WRL::ComPtr<ID3D11Texture2D> m_renderTargetTexture;
        Microsoft::WRL::ComPtr<ID3D11RenderTargetView> m_renderTargetView;
        Microsoft::WRL::ComPtr<ID3D11Texture2D> m_depthStencilTexture;
        Microsoft::WRL::ComPtr<ID3D11DepthStencilView> m_depthStencilView;
        Microsoft::WRL::ComPtr<ID3D11Texture2D> m_stagingTexture;

        Microsoft::WRL::ComPtr<ID3D11VertexShader> m_vertexShader;
        Microsoft::WRL::ComPtr<ID3D11PixelShader> m_pixelShader;
        Microsoft::WRL::ComPtr<ID3D11InputLayout> m_inputLayout;
        Microsoft::WRL::ComPtr<ID3D11Buffer> m_constantBuffer;
        Microsoft::WRL::ComPtr<ID3D11RasterizerState> m_rasterizerState;
        Microsoft::WRL::ComPtr<ID3D11DepthStencilState> m_depthStencilState;
        Microsoft::WRL::ComPtr<ID3D11SamplerState> m_samplerState;
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> m_whiteTextureSRV;
        Microsoft::WRL::ComPtr<ID3D11BlendState> m_blendState;
        std::unordered_map<std::string, Microsoft::WRL::ComPtr<ID3D11ShaderResourceView>> m_textureCache;
    };
}
