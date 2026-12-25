#pragma once

#include <Geode/Geode.hpp>
#include <Geode/ui/Popup.hpp>
#include <Geode/utils/function.hpp>

#include <memory>

class PackDownloadPopup : public geode::Popup {
public:
    struct DownloadState;

    static PackDownloadPopup* create(
        bool triggeredByMissingPack,
        geode::Function<void()> onSkipOrContinue = nullptr
    );

protected:
    bool init(
        bool triggeredByMissingPack,
        geode::Function<void()> onSkipOrContinue
    );
    ~PackDownloadPopup() override;

    void onClose(cocos2d::CCObject* sender) override;
    void keyBackClicked() override;

    void buildPromptView();
    void buildProgressView();
    void showPromptView(std::string const& errorBanner = "");
    void showProgressView();

    void onDownloadAuto(cocos2d::CCObject* sender);
    void onManualGitHub(cocos2d::CCObject* sender);
    void onOpenTextureLoader(cocos2d::CCObject* sender);
    void onSkip(cocos2d::CCObject* sender);
    void onCancelDownload(cocos2d::CCObject* sender);

    void pollDownloadProgress(float dt);
    void finishAndReload(std::filesystem::path const& installedDir);

    bool m_triggeredByMissingPack = false;
    bool m_hasUnappliedTlPack = false;
    bool m_downloading = false;
    bool m_invokedContinue = false;
    geode::Function<void()> m_onSkipOrContinue;

    cocos2d::CCNode* m_promptContainer = nullptr;
    cocos2d::CCNode* m_progressContainer = nullptr;

    cocos2d::CCLabelBMFont* m_promptBody = nullptr;
    cocos2d::CCLabelBMFont* m_errorLabel = nullptr;

    cocos2d::CCLabelBMFont* m_statusLabel = nullptr;
    cocos2d::CCLabelBMFont* m_statsLabel = nullptr;
    cocos2d::CCLabelBMFont* m_percentLabel = nullptr;
    cocos2d::CCLayerColor* m_progressFill = nullptr;
    float m_progressTrackInnerWidth = 326.f;

    std::shared_ptr<DownloadState> m_state;
};
