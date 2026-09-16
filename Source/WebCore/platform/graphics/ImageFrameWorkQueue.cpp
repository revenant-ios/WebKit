/*
 * Copyright (C) 2024 Apple Inc. All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY APPLE INC. ``AS IS'' AND ANY
 * EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED.  IN NO EVENT SHALL APPLE INC. OR
 * CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
 * EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
 * PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
 * PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY
 * OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#include "config.h"
#include "ImageFrameWorkQueue.h"

#include "BitmapImageSource.h"
#include "ImageDecoder.h"
#include "Logging.h"
#include <wtf/Lock.h>
#include <wtf/NeverDestroyed.h>
#include <wtf/SystemTracing.h>
#include <wtf/Vector.h>
#include <wtf/text/TextStream.h>

namespace WebCore {

Ref<ImageFrameWorkQueue> ImageFrameWorkQueue::create(BitmapImageSource& source)
{
    return adoptRef(*new ImageFrameWorkQueue(source));
}

ImageFrameWorkQueue::ImageFrameWorkQueue(BitmapImageSource& source)
    : m_source(source)
{
}

ImageFrameWorkQueue::RequestQueue& ImageFrameWorkQueue::requestQueue()
{
    if (!m_requestQueue)
        m_requestQueue = RequestQueue::create();

    return *m_requestQueue;
}

#if defined(WEBKIT_IOS6)

static WorkQueue& imageFrameWorkQueueDecodeThread()
{
    static NeverDestroyed<Ref<WorkQueue>> queue(WorkQueue::create("org.webkit.ImageDecoder"_s, WorkQueue::QOS::Default));
    return queue.get();
}

struct ImageFrameWorkQueuePendingDecode {
    Ref<ImageFrameWorkQueue> queue;
    Ref<BitmapImageSource> source;
    Ref<ImageDecoder> decoder;
    ImageFrameWorkQueue::Request request;
    unsigned generation { 0 };
};

static Lock imageFrameWorkQueuePendingLock;

static Vector<ImageFrameWorkQueuePendingDecode>& imageFrameWorkQueuePendingDecodes() WTF_REQUIRES_LOCK(imageFrameWorkQueuePendingLock)
{
    static NeverDestroyed<Vector<ImageFrameWorkQueuePendingDecode>> decodes;
    return decodes.get();
}

void ImageFrameWorkQueue::start()
{
    ASSERT(isMainThread());

    if (m_workQueue)
        return;

    RefPtr source = m_source.get();
    if (!source || !source->decoder())
        return;

    m_workQueue = &imageFrameWorkQueueDecodeThread();
}

void ImageFrameWorkQueue::removePendingDecodes()
{
    Vector<ImageFrameWorkQueuePendingDecode> removed;
    {
        Locker locker { imageFrameWorkQueuePendingLock };
        auto& pending = imageFrameWorkQueuePendingDecodes();
        for (size_t index = pending.size(); index--;) {
            if (pending[index].queue.ptr() != this)
                continue;
            removed.append(WTF::move(pending[index]));
            pending.removeAt(index);
        }
    }
}

bool ImageFrameWorkQueue::removeFromDecodeQueue(const Request& request)
{
    return m_decodeQueue.removeAllMatching([&](const Request& queued) {
        return request.isCompatibleWith(queued);
    }) > 0;
}

void ImageFrameWorkQueue::dispatch(const Request& request)
{
    ASSERT(isMainThread());

    RefPtr source = m_source.get();
    if (!source)
        return;

    RefPtr decoder = source->decoder();
    if (!decoder)
        return;

    if (!m_workQueue)
        m_workQueue = &imageFrameWorkQueueDecodeThread();

    {
        Locker locker { imageFrameWorkQueuePendingLock };
        auto& pending = imageFrameWorkQueuePendingDecodes();

        if (request.animatingState == ImageAnimatingState::No) {
            for (size_t index = pending.size(); index--;) {
                auto& entry = pending[index];
                if (entry.queue.ptr() != this || entry.request.animatingState != ImageAnimatingState::No || entry.request.index != request.index)
                    continue;
                if (!m_decodeQueue.isEmpty() && m_decodeQueue.last().index == entry.request.index && m_decodeQueue.last().animatingState == entry.request.animatingState)
                    m_decodeQueue.removeLast();
                pending.removeAt(index);
                break;
            }
        }

        pending.append(ImageFrameWorkQueuePendingDecode { Ref { *this }, source.releaseNonNull(), decoder.releaseNonNull(), request, m_generation.load() });
    }

    decodeQueue().append(request);

    protect(m_workQueue)->dispatch([] {
        ImageFrameWorkQueue::drainNextPendingDecode();
    });
}

void ImageFrameWorkQueue::drainNextPendingDecode()
{
    std::optional<ImageFrameWorkQueuePendingDecode> entry;
    {
        Locker locker { imageFrameWorkQueuePendingLock };
        auto& pending = imageFrameWorkQueuePendingDecodes();
        if (pending.isEmpty())
            return;
        entry = pending.takeLast();
    }

    Ref protectedThis = WTF::move(entry->queue);
    Ref protectedSource = WTF::move(entry->source);
    Ref protectedDecoder = WTF::move(entry->decoder);
    auto request = entry->request;
    auto generation = entry->generation;
    entry = std::nullopt;

    if (generation != protectedThis->m_generation.load())
        return;

    TraceScope tracingScope(AsyncImageDecodeStart, AsyncImageDecodeEnd);

    auto minimumDecodingDuration = protectedThis->minimumDecodingDurationForTesting();

    MonotonicTime startingTime;
    if (minimumDecodingDuration > 0_s)
        startingTime = MonotonicTime::now();

    RefPtr<NativeImage> nativeImage;
    DecodingDestination decodingDestination = request.options.decodingDestination();

    if (auto result = protectedDecoder->createNativeImageAtIndex(request.index, request.subsamplingLevel, request.options)) {
        nativeImage = WTF::move(std::get<Ref<NativeImage>>(*result));
        decodingDestination = std::get<DecodingDestination>(*result);
    }

    request.options = { request.options.decodingMode(), decodingDestination, request.options.sizeForDrawing() };

    if (minimumDecodingDuration > 0_s) {
        auto actualDecodingDuration = MonotonicTime::now() - startingTime;
        if (minimumDecodingDuration > actualDecodingDuration)
            sleep(minimumDecodingDuration - actualDecodingDuration);
    }

    callOnMainThread([protectedThis = WTF::move(protectedThis), protectedSource = WTF::move(protectedSource), request, generation, nativeImage = WTF::move(nativeImage)] () mutable {
        if (generation != protectedThis->m_generation.load()) {
            LOG(Images, "ImageFrameWorkQueue::%s - %p - url: %s. Decoding was cancelled at index = %d.", __FUNCTION__, protectedThis.ptr(), protectedSource->sourceUTF8().data(), request.index);
            return;
        }

        if (!protectedThis->removeFromDecodeQueue(request)) {
            LOG(Images, "ImageFrameWorkQueue::%s - %p - url: %s. DecodeQueue was cleared at index = %d.", __FUNCTION__, protectedThis.ptr(), protectedSource->sourceUTF8().data(), request.index);
            return;
        }

        protectedSource->imageFrameDecodeAtIndexHasFinished(request.index, request.subsamplingLevel, request.animatingState, request.options, WTF::move(nativeImage));
    });
}

#else

void ImageFrameWorkQueue::start()
{
    ASSERT(isMainThread());

    if (m_workQueue)
        return;

    RefPtr decoder = m_source.get()->decoder();
    if (!decoder)
        return;

    m_workQueue = WorkQueue::create("org.webkit.ImageDecoder"_s, WorkQueue::QOS::Default);

    protect(m_workQueue)->dispatch([protectedThis = Ref { *this }, protectedWorkQueue = Ref { *m_workQueue }, protectedSource = m_source.get(), protectedDecoder = Ref { *decoder }, protectedRequestQueue = Ref { requestQueue() }] () mutable {
        Request request;
        while (protectedRequestQueue->dequeue(request)) {
            TraceScope tracingScope(AsyncImageDecodeStart, AsyncImageDecodeEnd);

            auto minimumDecodingDuration = protectedThis->minimumDecodingDurationForTesting();

            MonotonicTime startingTime;
            if (minimumDecodingDuration > 0_s)
                startingTime = MonotonicTime::now();

            RefPtr<NativeImage> nativeImage;
            DecodingDestination decodingDestination = request.options.decodingDestination();

            if (auto result = protectedDecoder->createNativeImageAtIndex(request.index, request.subsamplingLevel, request.options)) {
                nativeImage = WTF::move(std::get<Ref<NativeImage>>(*result));
                decodingDestination = std::get<DecodingDestination>(*result);
            }

            request.options = { request.options.decodingMode(), decodingDestination, request.options.sizeForDrawing() };

            if (minimumDecodingDuration > 0_s) {
                auto actualDecodingDuration = MonotonicTime::now() - startingTime;
                if (minimumDecodingDuration > actualDecodingDuration)
                    sleep(minimumDecodingDuration - actualDecodingDuration);
            }

            callOnMainThread([protectedThis, protectedWorkQueue, protectedSource, request, nativeImage = WTF::move(nativeImage)] () mutable {
                if (protectedWorkQueue.ptr() != protectedThis->m_workQueue || protectedSource.ptr() != protectedThis->m_source.get().ptr()) {
                    LOG(Images, "ImageFrameWorkQueue::%s - %p - url: %s. WorkQueue was recreated at index = %d.", __FUNCTION__, protectedThis.ptr(), protectedSource->sourceUTF8().data(), request.index);
                    return;
                }

                if (!protectedThis->removeFromDecodeQueue(request)) {
                    LOG(Images, "ImageFrameWorkQueue::%s - %p - url: %s. DecodeQueue was cleared at index = %d.", __FUNCTION__, protectedThis.ptr(), protectedSource->sourceUTF8().data(), request.index);
                    return;
                }

                protectedSource->imageFrameDecodeAtIndexHasFinished(request.index, request.subsamplingLevel, request.animatingState, request.options, WTF::move(nativeImage));
            });
        }

        callOnMainThread([protectedThis = WTF::move(protectedThis), protectedWorkQueue = WTF::move(protectedWorkQueue), protectedSource = WTF::move(protectedSource)] () mutable { });
    });
}

void ImageFrameWorkQueue::dispatch(const Request& request)
{
    ASSERT(isMainThread());

    protect(requestQueue())->enqueue(request);
    decodeQueue().append(request);

    start();
}

#endif

void ImageFrameWorkQueue::stop()
{
    ASSERT(isMainThread());

#if defined(WEBKIT_IOS6)
    ++m_generation;
    removePendingDecodes();
#endif

    Ref source = m_source.get();

    for (auto& request : m_decodeQueue) {
        LOG(Images, "ImageFrameWorkQueue::%s - %p - url: %s. Decoding was cancelled for frame at index = %d.", __FUNCTION__, this, source->sourceUTF8().data(), request.index);
        source->destroyNativeImageAtIndex(request.index);
    }

    if (m_requestQueue) {
        protect(m_requestQueue)->close();
        m_requestQueue = nullptr;
    }

    m_decodeQueue.clear();
    m_workQueue = nullptr;
}

bool ImageFrameWorkQueue::isPendingDecodingAtIndex(unsigned index, SubsamplingLevel subsamplingLevel, const DecodingOptions& options) const
{
    ASSERT(isMainThread());

    auto it = std::find_if(m_decodeQueue.begin(), m_decodeQueue.end(), [index, subsamplingLevel, &options](const Request& request) {
        return request.index == index && subsamplingLevel >= request.subsamplingLevel && request.options.isCompatibleWith(options);
    });
    return it != m_decodeQueue.end();
}

void ImageFrameWorkQueue::dump(TextStream& ts) const
{
    if (isIdle())
        return;

    ts.dumpProperty("pending-for-decoding"_s, m_decodeQueue.size());
}

}
