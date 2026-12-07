#pragma once
#include <dshow.h>

namespace parallaxrt {
// The allocator already reserves Full stereo capacity. Do not reconnect a live
// renderer: it can reject ReceiveConnection or wait on its own streaming thread.
// Acceptance is followed by a sample-attached type in OutputPin::deliver.
inline HRESULT acceptStereoLayout(IPin* downstream, const AM_MEDIA_TYPE& type) {
    if (!downstream) return E_POINTER;
    IPinConnection* dynamic = nullptr;
    HRESULT accepted;
    if (SUCCEEDED(downstream->QueryInterface(IID_IPinConnection,
            reinterpret_cast<void**>(&dynamic)))) {
        accepted = dynamic->DynamicQueryAccept(&type);
        dynamic->Release();
    } else {
        accepted = downstream->QueryAccept(&type);
    }
    return accepted == S_OK ? S_OK : VFW_E_TYPE_NOT_ACCEPTED;
}
}
