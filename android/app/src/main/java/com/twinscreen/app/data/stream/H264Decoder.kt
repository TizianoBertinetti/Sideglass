package com.twinscreen.app.data.stream

import android.media.MediaCodec
import android.media.MediaCodecInfo
import android.media.MediaCodecList
import android.media.MediaFormat
import android.os.Build
import android.os.Handler
import android.os.HandlerThread
import android.os.Process
import android.util.Log
import android.view.Surface
import java.util.concurrent.ArrayBlockingQueue
import java.util.concurrent.ConcurrentHashMap
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicLong

/**
 * Low-latency H.264 / HEVC decoder modelled on Moonlight-Android:
 * - Picks the decoder that advertises FEATURE_LowLatency (on Snapdragon: c2.qti.*.decoder.low_latency).
 * - Uses asynchronous MediaCodec.Callback on a dedicated high-priority HandlerThread.
 * - Matches the Surface refresh rate to the stream FPS via Surface.setFrameRate (avoids 60-on-90Hz judder).
 */
object DecoderOverrides {
    @Volatile var forcedName: String? = null
    @Volatile var firstAttempt: Int = 0
}

data class DecoderLimits(val maxWidth: Int, val maxHeight: Int, val maxBlocksPerFrame: Int, val name: String = "")

class H264Decoder(
    surface: Surface,
    width: Int,
    height: Int,
    fps: Int,
    private val mimeType: String = MediaFormat.MIMETYPE_VIDEO_AVC,
) {
    private val codec: MediaCodec
    val codecName: String
    private val running = AtomicBoolean(true)
    private val failed = AtomicBoolean(false)
    private val released = AtomicBoolean(false)
    val isFailed: Boolean get() = failed.get()
    private val renderedFrames = AtomicInteger(0)
    private val totalRendered = AtomicInteger(0)

    /** Frames shown since the decoder started (never reset; used to ack the stream start). */
    val renderedTotal: Int get() = totalRendered.get()
    private val droppedFrames = AtomicInteger(0)
    private val lastQueuedPtsUs = AtomicLong(0L)
    private val latencySumUs = AtomicLong(0)
    private val latencyCount = AtomicInteger(0)

    private val availableInputs = ArrayBlockingQueue<Int>(16)
    private val codecThread = HandlerThread("TwinScreen-Codec", Process.THREAD_PRIORITY_URGENT_DISPLAY).apply {
        start()
    }
    private val codecHandler = Handler(codecThread.looper)

    init {
        try {
            applySurfaceFrameRate(surface, fps)
            val (c, name) = createAndStartCodec(surface, width, height, fps)
            codec = c
            codecName = name
        } catch (t: Throwable) {
            runCatching { codecThread.quitSafely() }
            throw t
        }
    }

    private fun applySurfaceFrameRate(surface: Surface, fps: Int) {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
            runCatching {
                surface.setFrameRate(
                    fps.toFloat(),
                    Surface.FRAME_RATE_COMPATIBILITY_FIXED_SOURCE,
                    Surface.CHANGE_FRAME_RATE_ALWAYS,
                )
            }
        } else if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            runCatching {
                surface.setFrameRate(
                    fps.toFloat(),
                    Surface.FRAME_RATE_COMPATIBILITY_FIXED_SOURCE,
                )
            }
        }
    }

    /** [discarded]: that attempt did not start, and its late callbacks must not touch the next one. */
    private fun buildCallback(discarded: AtomicBoolean): MediaCodec.Callback = object : MediaCodec.Callback() {
        override fun onInputBufferAvailable(codec: MediaCodec, index: Int) {
            if (!running.get() || discarded.get()) return
            availableInputs.offer(index)
        }

        override fun onOutputBufferAvailable(
            codec: MediaCodec,
            index: Int,
            info: MediaCodec.BufferInfo,
        ) {
            if (!running.get()) {
                runCatching { codec.releaseOutputBuffer(index, false) }
                return
            }
            try {
                val nowUs = System.nanoTime() / 1000L
                val ageUs = nowUs - info.presentationTimeUs
                if (ageUs > 100_000L && lastQueuedPtsUs.get() > info.presentationTimeUs) {
                    codec.releaseOutputBuffer(index, false)
                    droppedFrames.incrementAndGet()
                    return
                }
                codec.releaseOutputBuffer(index, true)
                renderedFrames.incrementAndGet()
                totalRendered.incrementAndGet()
                if (ageUs >= 0) {
                    latencySumUs.addAndGet(ageUs)
                    latencyCount.incrementAndGet()
                }
            } catch (_: IllegalStateException) {
                // Codec already stopped/released
            } catch (ex: Exception) {
                if (running.get()) Log.w("TwinScreen", "Output callback error: ${ex.message}")
            }
        }

        override fun onError(codec: MediaCodec, e: MediaCodec.CodecException) {
            if (discarded.get()) return
            if (running.get()) {
                Log.w("TwinScreen", "MediaCodec async error: ${e.diagnosticInfo}")
            }
            failed.set(true)
            running.set(false)
        }

        override fun onOutputFormatChanged(codec: MediaCodec, format: MediaFormat) {
            Log.i("TwinScreen", "Decoder output format: $format")
        }
    }

    private fun createAndStartCodec(surface: Surface, width: Int, height: Int, fps: Int): Pair<MediaCodec, String> {
        var lastError: Exception? = null
        val forced = DecoderOverrides.forcedName
        val ordered = findDecoders(mimeType).let { list ->
            if (forced != null) list.filter { it.name == forced } + list.filter { it.name != forced } else list
        }
        val hardware = ordered.filterNot { isSoftwareCodec(it) }
        val retries = List(4) { listOf<MediaCodecInfo?>(null) + hardware }.flatten()
        val candidates = hardware + retries + (ordered - hardware.toSet())
        for (info in candidates) {
            if (info == null) {
                if (Thread.currentThread().isInterrupted) break
                Thread.sleep(500)
                continue
            }
            val isQualcomm = info.name.startsWith("c2.qti", true) || info.name.startsWith("omx.qcom", true)
            val supportsLowLatency = Build.VERSION.SDK_INT >= Build.VERSION_CODES.R && runCatching {
                info.getCapabilitiesForType(mimeType)
                    .isFeatureSupported(MediaCodecInfo.CodecCapabilities.FEATURE_LowLatency)
            }.getOrDefault(false)
            for (attempt in DecoderOverrides.firstAttempt.coerceIn(0, 2)..2) {
                var candidate: MediaCodec? = null
                val discarded = AtomicBoolean(false)
                try {
                    val format = MediaFormat.createVideoFormat(mimeType, width, height).apply {
                        setInteger(MediaFormat.KEY_MAX_INPUT_SIZE, width * height)
                        setInteger(MediaFormat.KEY_FRAME_RATE, fps)
                        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.N) {
                            setInteger(MediaFormat.KEY_COLOR_STANDARD, MediaFormat.COLOR_STANDARD_BT709)
                            setInteger(MediaFormat.KEY_COLOR_RANGE, MediaFormat.COLOR_RANGE_LIMITED)
                            setInteger(MediaFormat.KEY_COLOR_TRANSFER, MediaFormat.COLOR_TRANSFER_SDR_VIDEO)
                        }
                        if (attempt <= 1) {
                            if (supportsLowLatency && Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
                                setInteger(MediaFormat.KEY_LOW_LATENCY, 1)
                            }
                            setInteger(MediaFormat.KEY_PRIORITY, 0)
                            if (isQualcomm) {
                                setInteger(MediaFormat.KEY_OPERATING_RATE, Short.MAX_VALUE.toInt())
                            }
                        }
                        if (attempt == 0 && isQualcomm && Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
                            setInteger("vendor.qti-ext-dec-picture-order.enable", 1)
                            setInteger("vendor.qti-ext-dec-low-latency.enable", 1)
                        }
                    }
                    candidate = MediaCodec.createByCodecName(info.name)
                    candidate.setCallback(buildCallback(discarded), codecHandler)
                    candidate.configure(format, surface, null, 0)
                    candidate.start()
                    Log.i("TwinScreen", "MediaCodec started ($mimeType async): ${info.name} ${width}x$height attempt=$attempt")
                    return candidate to info.name
                } catch (ex: Exception) {
                    Log.w("TwinScreen", "Codec ${info.name} attempt=$attempt failed: ${ex.message}")
                    discarded.set(true)
                    runCatching { candidate?.release() }
                    availableInputs.clear()
                    failed.set(false)
                    running.set(true)
                    lastError = ex
                }
            }
        }
        throw lastError ?: IllegalStateException("No decoder ($mimeType) supports ${width}x$height")
    }

    companion object {
        private fun isSoftwareCodec(info: MediaCodecInfo): Boolean =
            info.name.startsWith("c2.android.", true) || info.name.startsWith("OMX.google.", true)

        /** The device's codecs don't change while the app runs, and each connection asks for them several times. */
        private val installedCodecs by lazy { MediaCodecList(MediaCodecList.REGULAR_CODECS).codecInfos }
        private val decodersByMime = ConcurrentHashMap<String, List<MediaCodecInfo>>()

        fun findDecoders(mime: String): List<MediaCodecInfo> = decodersByMime.getOrPut(mime) { sortedDecoders(mime) }

        private fun sortedDecoders(mime: String): List<MediaCodecInfo> {
            val all = installedCodecs.filter { info ->
                !info.isEncoder &&
                    info.supportedTypes.any { it.equals(mime, true) } &&
                    !(Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q && info.isAlias) &&
                    !info.name.contains("secure", true)
            }
            fun lowLatency(info: MediaCodecInfo): Boolean =
                Build.VERSION.SDK_INT >= Build.VERSION_CODES.R && runCatching {
                    info.getCapabilitiesForType(mime)
                        .isFeatureSupported(MediaCodecInfo.CodecCapabilities.FEATURE_LowLatency)
                }.getOrDefault(false)

            val hw = all.filterNot(::isSoftwareCodec)
            return hw.filter(::lowLatency) + hw.filterNot(::lowLatency) + all.filter(::isSoftwareCodec)
        }

        fun supportsHardwareHevc(): Boolean =
            findDecoders(MediaFormat.MIMETYPE_VIDEO_HEVC).any { !isSoftwareCodec(it) }

        /** What both H.264 and (if there is hardware for it) HEVC can take: the PC picks the codec. */
        fun commonLimits(): DecoderLimits {
            val avc = probeLimits(MediaFormat.MIMETYPE_VIDEO_AVC)
            if (!supportsHardwareHevc()) return avc
            val hevc = probeLimits(MediaFormat.MIMETYPE_VIDEO_HEVC)
            return DecoderLimits(
                maxWidth = minPositive(avc.maxWidth, hevc.maxWidth),
                maxHeight = minPositive(avc.maxHeight, hevc.maxHeight),
                maxBlocksPerFrame = minPositive(avc.maxBlocksPerFrame, hevc.maxBlocksPerFrame),
                name = "${avc.name}+${hevc.name}",
            )
        }

        /** 0 = unknown: the other one decides. */
        private fun minPositive(a: Int, b: Int): Int = if (a <= 0) b else if (b <= 0) a else minOf(a, b)

        fun probeLimits(mime: String = MediaFormat.MIMETYPE_VIDEO_AVC): DecoderLimits {
            val info = findDecoders(mime).firstOrNull() ?: return DecoderLimits(0, 0, 0)
            return runCatching {
                val caps = info.getCapabilitiesForType(mime).videoCapabilities
                val maxW = caps.supportedWidths.upper
                // The height allowed at full width only measures the frame size: a portrait screen can be taller.
                val blocks = ((maxW + 15) / 16) * ((caps.getSupportedHeightsFor(maxW).upper + 15) / 16)
                DecoderLimits(maxW, caps.supportedHeights.upper, blocks, info.name)
            }.getOrDefault(DecoderLimits(0, 0, 0, info.name))
        }
    }

    /** Feeds one complete Annex-B access unit. Returns false if the decoder could not take it. */
    fun decodeAccessUnit(frameData: ByteArray, length: Int, isKeyFrame: Boolean): Boolean {
        if (!running.get() || length < 4 || length > frameData.size) return false
        val inputIndex = try {
            availableInputs.poll(16, TimeUnit.MILLISECONDS)
        } catch (_: InterruptedException) {
            return false
        } ?: return false

        if (!running.get()) return false
        return try {
            val inputBuffer = codec.getInputBuffer(inputIndex) ?: return false
            inputBuffer.clear()
            if (length > inputBuffer.remaining()) {
                Log.w("TwinScreen", "Dropping oversized access unit ($length > ${inputBuffer.remaining()})")
                codec.queueInputBuffer(inputIndex, 0, 0, 0L, 0)
                droppedFrames.incrementAndGet()
                return false
            }
            inputBuffer.put(frameData, 0, length)
            val flags = if (isKeyFrame) MediaCodec.BUFFER_FLAG_KEY_FRAME else 0
            val ptsUs = System.nanoTime() / 1000L
            lastQueuedPtsUs.set(ptsUs)
            codec.queueInputBuffer(inputIndex, 0, length, ptsUs, flags)
            true
        } catch (_: IllegalStateException) {
            false
        }
    }

    fun takeRenderedFrames(): Int = renderedFrames.getAndSet(0)

    fun takeDroppedFrames(): Int = droppedFrames.getAndSet(0)

    /** Average time from queueInputBuffer() to the frame being handed to the display, in ms. */
    fun takeAvgDecodeLatencyMs(): Float {
        val n = latencyCount.getAndSet(0)
        val sum = latencySumUs.getAndSet(0)
        return if (n == 0) 0f else sum / n / 1000f
    }

    fun release() {
        running.set(false)
        if (!released.compareAndSet(false, true)) return
        availableInputs.clear()
        runCatching { codec.stop() }
        runCatching { codec.release() }
        runCatching { codecThread.quitSafely() }
    }
}
