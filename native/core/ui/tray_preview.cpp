// WeChat draws a single layered Qt window. Extract its foreground in memory;
// the window itself still owns all input, scrolling and accessibility.
#include "ui/tray_panel.h"

#include <algorithm>
#include <atomic>

namespace atrium {

struct TrayPanel::PreviewFrame {
    HWND source;
    DWORD pid;
    RECT bounds;
    int dpi;
    ULONGLONG started = GetTickCount64();
    std::atomic<bool> ready{false};
    IconImage light, dark;

    int Px(int dip) const { return MulDiv(dip, dpi, 96); }

    void Extract(const BYTE* bits, int width, int height)
    {
        // Only handle the known light list layout. Sample the empty strip
        // inside the left edge, outside avatars, labels and scrollbar.
        const int pad = Px(20), w = width - pad * 2, h = height - pad * 2;
        const auto pixel = [&](int x, int y) { return bits + ((y + pad) * width + x + pad) * 4; };
        int matches = 0;
        for (int y = Px(12); y < h - Px(12); ++y) {
            const BYTE* p = pixel(Px(10), y);
            if (p[2] >= 205 && p[2] <= 245 && std::abs(p[0] - p[2]) < 8 && std::abs(p[1] - p[2]) < 8)
                ++matches;
        }
        if (matches < (h - Px(24)) * 8 / 10)
            return;

        std::vector<BYTE> white(w * h * 4), black(white.size());
        const int avatarLeft = Px(17), avatarRight = Px(53), edge = Px(5);
        const int badgeStart = Px(35), badgeEnd = Px(65);
        for (int y = edge; y < h - edge; ++y) {
            const BYTE* bg = pixel(Px(10), y);
            int detail = 0;
            for (int x = avatarLeft; x < avatarRight; ++x) {
                const BYTE* p = pixel(x, y);
                if (std::abs(p[2] - bg[2]) + std::abs(p[1] - bg[1]) + std::abs(p[0] - bg[0]) > 10)
                    ++detail;
            }
            // Detect avatar scanlines rather than assuming a fixed scroll offset.
            const bool avatar = detail > (avatarRight - avatarLeft) / 2;
            // Keep the white digits *between* the red edges of a badge too.
            int first = badgeEnd, last = -1;
            for (int x = badgeStart; x < badgeEnd; ++x) {
                const BYTE* p = pixel(x, y);
                if (p[2] > 180 && p[2] > p[1] + 35) {
                    first = std::min(first, x);
                    last = x;
                }
            }
            const int hover = bg[2] < 230 && bg[2] > 185 ? 32 : 0;
            for (int x = edge; x < w - edge; ++x) {
                const BYTE* p = pixel(x, y);
                const int i = (y * w + x) * 4;
                if ((avatar && x >= avatarLeft && x < avatarRight) || (x >= first && x <= last)) {
                    for (int channel = 0; channel < 3; ++channel)
                        white[i + channel] = black[i + channel] = p[channel];
                    white[i + 3] = black[i + 3] = 255;
                } else {
                    const int ink = std::clamp((bg[1] - p[1]) * 255 / std::max(1, bg[1] - 25), 0, 255);
                    const BYTE alpha = BYTE(ink + hover * (255 - ink) / 255);
                    white[i] = white[i + 1] = white[i + 2] = white[i + 3] = black[i + 3] = alpha;
                }
            }
        }
        light = IconImage(w, h, std::move(white));
        dark = IconImage(w, h, std::move(black));
    }

    void Capture()
    {
        const int w = bounds.right - bounds.left, h = bounds.bottom - bounds.top;
        DWORD current = 0;
        GetWindowThreadProcessId(source, &current);
        if (current != pid || !IsWindowVisible(source))
            return;
        BITMAPINFO info{};
        info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        info.bmiHeader.biWidth = w;
        info.bmiHeader.biHeight = -h;
        info.bmiHeader.biPlanes = 1;
        info.bmiHeader.biBitCount = 32;
        HDC dc = CreateCompatibleDC(nullptr);
        if (!dc)
            return;
        void* bits = nullptr;
        if (HBITMAP bitmap = CreateDIBSection(dc, &info, DIB_RGB_COLORS, &bits, nullptr, 0)) {
            HGDIOBJ old = SelectObject(dc, bitmap);
            if (PrintWindow(source, dc, PW_RENDERFULLCONTENT)) {
                GdiFlush();
                Extract(static_cast<const BYTE*>(bits), w, h);
            }
            SelectObject(dc, old);
            DeleteObject(bitmap);
        }
        DeleteDC(dc);
    }

    static void CALLBACK Run(PTP_CALLBACK_INSTANCE, void* context)
    {
        std::unique_ptr<std::shared_ptr<PreviewFrame>> job(static_cast<std::shared_ptr<PreviewFrame>*>(context));
        (*job)->Capture();
        (*job)->ready.store(true);
    }
};

void TrayPanel::RefreshPreviewGlass(HWND popup, RECT bounds, int dpi)
{
    const int w = bounds.right - bounds.left, h = bounds.bottom - bounds.top;
    if (dpi < 96 || dpi > 384 || std::abs(w - MulDiv(290, dpi, 96)) > 2 || h < MulDiv(90, dpi, 96) || h > MulDiv(400, dpi, 96)) {
        if (previewGlass_)
            previewGlass_->Hide(false);
        pendingPreview_.reset();
        return;
    }
    if (auto frame = pendingPreview_) {
        if (!frame->ready.load()) {
            if (previewGlass_ && GetTickCount64() - frame->started > 200)
                previewGlass_->Hide(false);
            return;
        }
        if (frame->light.Data() && EqualRect(&frame->bounds, &bounds)) {
            if (!previewGlass_) {
                previewGlass_ = std::make_unique<Surface>(GetModuleHandleW(nullptr), L"Atrium Chat Preview", false, 12.f, false, true);
                previewGlass_->UseDesktopBackdrop();
                previewGlass_->SetRadius(16);
            }
            auto& glass = *previewGlass_;
            RECT card = bounds;
            InflateRect(&card, -frame->Px(20), -frame->Px(20));
            glass.ForgetImage(L"preview");
            glass.ForgetImage(L"previewDark");
            glass.paint = [frame](Canvas& c) {
                const auto rect = D2D1::RectF(0, 0, frame->light.width / c.scale, frame->light.height / c.scale);
                if (c.panel)
                    c.Fill(rect, 16, c.theme.panel);
                const bool dark = c.DarkAt(rect) >= .5f;
                c.Image(dark ? L"previewDark" : L"preview", dark ? frame->dark : frame->light, rect);
                c.Line(16, rect.bottom - 52, rect.right - 16, rect.bottom - 52, c.theme.divider);
            };
            const RECT shown = glass.Rect();
            if (!glass.Visible() || !EqualRect(&card, &shown))
                glass.Show(card, false, {card.left, card.top}, false);
            else
                glass.Invalidate();
        } else if (previewGlass_)
            previewGlass_->Hide(false);
    }
    // PrintWindow can wait on the owner. Never block the menu bar or queue
    // another frame while this one is outstanding.
    pendingPreview_ = std::make_shared<PreviewFrame>();
    pendingPreview_->source = popup;
    pendingPreview_->pid = chatPid_;
    pendingPreview_->bounds = bounds;
    pendingPreview_->dpi = dpi;
    auto job = std::make_unique<std::shared_ptr<PreviewFrame>>(pendingPreview_);
    if (TrySubmitThreadpoolCallback(PreviewFrame::Run, job.get(), nullptr))
        job.release();
    else {
        pendingPreview_.reset();
        if (previewGlass_)
            previewGlass_->Hide(false);
    }
}

} // namespace atrium
