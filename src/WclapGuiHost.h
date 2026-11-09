// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Björn Þór Jónsson
// WclapGuiHost — the small gui-host surface WclapEngineView needs, so the view can show ANY hosted
// WCLAP's own editor page: a single WclapEngine (synthis-et4.4) or one DEVICE of a WclapRack
// (rack device overlay, synthis rack UI). Implementations relay clap.webview frames between the
// guest and the view's WKWebView; the page itself lives in the bundle's ui/ and is served by the view.
//
// Compiled only with KROMOSYNTH_HAS_WCLAP. Message thread only, except PageSink, which may be called
// from the audio thread and must only queue (see WclapEngineView).

#pragma once

#if KROMOSYNTH_HAS_WCLAP

#include <juce_core/juce_core.h>

#include <functional>

struct WclapGuiHost
{
    using PageSink = std::function<void (const void* data, size_t size)>;

    struct GuiOpenResult
    {
        bool ok = false;
        juce::String detail;
        juce::String uri;                    ///< start page, e.g. "/ui/index.html"
        juce::uint32 width = 0, height = 0;  ///< the guest's idea of the editor size, logical pixels
    };

    virtual ~WclapGuiHost() = default;

    virtual GuiOpenResult guiOpen (PageSink toPage) = 0;
    virtual void guiClose() = 0;
    /** page -> guest. One protocol frame, exactly the bytes the page posted. */
    virtual bool guiReceive (const void* data, size_t size) = 0;
    /** Runs a due guest main-thread callback (request_callback). Cheap when nothing is due. */
    virtual void guiService() = 0;
    /** Bumped each time the underlying guest instance is (re)created: a view built for an older one is stale. */
    virtual int generation() const noexcept = 0;
    /** The bundle directory whose ui/ the view serves. */
    virtual juce::File bundleDir() const = 0;
};

#endif // KROMOSYNTH_HAS_WCLAP
