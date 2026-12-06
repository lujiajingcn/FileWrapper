#include "mainwindow.h"
#include "ui_mainwindow.h"
#include <QFile>
#include <QFileInfo>
#include <QDebug>
#include <QTimer>
#include <QSlider>
#include <QDateTime>
#include <QCoreApplication>
#include <QThread>
#include <QMutexLocker>
#include <QElapsedTimer>
#include <QSize>
#include <QStatusBar>
#include <QPixmap>
#include <QStringList>
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
#include <QAudioDevice>
#include <QMediaDevices>
#endif
#include <cstring>
#include <cstdio>
#include <cerrno>
#include <limits>

extern "C"
{
    #include <libavutil/error.h>
}

// ============================================================
// 自定义内存 IO 回调
// ============================================================
// 旧实现把整个文件一次性塞进 AVIOContext 的 buffer，且 read / seek 回调全为 NULL。
// FFmpeg 因此把该 IO 标记为不可 seek（pb->seekable == 0、avio_size() 返回 ENOSYS）：
//   - FLV / MPEG-TS / AVI 的 av_seek_frame 直接返回「Operation not permitted」；
//   - MP3 / TS 拿不到文件长度，duration 估算失败，进度条被强行设成 60 秒；
//   - 而 MP4 / MOV / MKV / WebM / ASF 恰好因为整个文件都在同一块 buffer 内、
//     FFmpeg 能做 buffer 内 seek，表现正常。
// 这就是「只有部分格式不能拖动进度条」的原因。提供 read/seek 回调后所有容器统一可 seek。
static int memIORead(void *opaque, uint8_t *buf, int bufSize)
{
    MemIOData *m = static_cast<MemIOData *>(opaque);
    if (!m || !m->data || bufSize <= 0)
        return AVERROR(EINVAL);
    qint64 remain = m->size - m->pos;
    if (remain <= 0)
        return AVERROR_EOF;
    int n = (int)qMin<qint64>(remain, bufSize);
    memcpy(buf, m->data + m->pos, (size_t)n);
    m->pos += n;
    return n;
}

static int64_t memIOSeek(void *opaque, int64_t offset, int whence)
{
    MemIOData *m = static_cast<MemIOData *>(opaque);
    if (!m)
        return AVERROR(EINVAL);
    if (whence == AVSEEK_SIZE)
        return m->size;
    int w = whence & ~AVSEEK_FORCE;
    int64_t base = 0;
    if (w == SEEK_CUR)      base = m->pos;
    else if (w == SEEK_END) base = m->size;
    else if (w != SEEK_SET) return AVERROR(EINVAL);
    // P2-14：base + offset 的有符号溢出检查（伪造/异常时间轴时不能让偏移回绕）
    if ((offset > 0 && base > std::numeric_limits<int64_t>::max() - offset)
        || (offset < 0 && base < std::numeric_limits<int64_t>::min() - offset))
        return AVERROR(EINVAL);
    int64_t newPos = base + offset;
    if (newPos < 0)
        return AVERROR(EINVAL);
    m->pos = newPos;   // 允许越过文件尾；后续 read 返回 EOF，与真实文件行为一致
    return newPos;
}

// P1-18：FFmpeg 中断回调。停止/换文件时把标志置 1，
// 让阻塞中的 avformat_open_input / find_stream_info / 协议读取尽快返回，
// 而不是一直卡到 GUI 侧 30 秒超时。
static int fwIoInterruptCallback(void *opaque)
{
    const auto *p = static_cast<const std::atomic<int> *>(opaque);
    return (p != nullptr && p->load(std::memory_order_relaxed) != 0) ? 1 : 0;
}

// FFmpeg 返回码 -> 可读文本。以前这些细节只进 qWarning，界面上一律是
// 「插件无法显示该文件」，用户根本不知道是文件坏了还是环境缺东西。
static QString avErrText(int nRet)
{
    char szBuf[AV_ERROR_MAX_STRING_SIZE] = { 0 };
    if (av_strerror(nRet, szBuf, sizeof(szBuf)) < 0)
        return QStringLiteral("FFmpeg error %1").arg(nRet);
    return QString::fromUtf8(szBuf);
}

// QAudio::Error -> 枚举名（"错误码 1"对用户没有意义，OpenError 才有）
static const char *audioErrorName(int nErr)
{
    switch (nErr)
    {
    case QAudio::NoError:       return "NoError";
    case QAudio::OpenError:     return "OpenError";
    case QAudio::IOError:       return "IOError";
    case QAudio::UnderrunError: return "UnderrunError";
    case QAudio::FatalError:    return "FatalError";
    default:                    return "UnknownError";
    }
}

// diagnoseAudioFailure() 的两种"还没到 QAudioSink 就已知"的原因
static const int kAudioNoDevice        = -1;
static const int kAudioFormatUnsupported = -2;

// 秒 -> m:ss / h:mm:ss（失败页与进度条口径一致）
static QString formatClock(qint64 nMs)
{
    if (nMs < 0) nMs = 0;
    const qint64 nTotalSec = nMs / 1000;
    const qint64 nH = nTotalSec / 3600;
    const qint64 nM = (nTotalSec % 3600) / 60;
    const qint64 nS = nTotalSec % 60;
    if (nH > 0)
        return QStringLiteral("%1:%2:%3").arg(nH)
                .arg(nM, 2, 10, QChar('0')).arg(nS, 2, 10, QChar('0'));
    return QStringLiteral("%1:%2").arg(nM).arg(nS, 2, 10, QChar('0'));
}

// ============================================================
// VideoWorker 实现 — 运行在独立线程，负责所有解码 + 帧调度
// ============================================================

VideoWorker::VideoWorker(QObject *parent)
    : QObject(parent), m_lastPtsMs(0)
{
}

VideoWorker::~VideoWorker()
{
    // 兜底释放：正常路径由 releaseVideoResources() 在解码线程停止后调用，
    // 这里防止异常路径（线程未退出、worker 直接被删）导致资源泄漏。
    releaseVideoResources();
}

void VideoWorker::setContexts(AVFormatContext *fmtCtx,
                              AVCodecContext *vCodecCtx, int videoIdx,
                              AVCodecContext *aCodecCtx, int audioIdx,
                              int width, int height,
                              AVPixelFormat srcPixFmt,
                              AVFrame *frame, AVFrame *audioFrame,
                              SwrContext *swr, uint8_t *aOutBuf,
                              std::shared_ptr<QMutex> aMutex, std::shared_ptr<QByteArray> aByteBuf,
                              int outSampleRate, int genId,
                              int audioOutBufCapacity,
                              quint64 runId)
{
    QMutexLocker locker(&m_mutex);
    // P0-4：新上下文对应新的 runId。任何旧 runId 的排队任务都会在入口直接退出。
    m_contextRunId.store(runId, std::memory_order_release);
    pFormatCtx = fmtCtx;
    pCodecCtx  = vCodecCtx;
    videoindex = videoIdx;
    this->aCodecCtx  = aCodecCtx;
    audioindex = audioIdx;
    srcW = width;
    srcH = height;
    m_srcPixFmt = srcPixFmt;
    pFrame = frame;
    pAudioFrame = audioFrame;
    swr_ctx = swr;
    audio_out_buffer = aOutBuf;
    m_audioMutex = aMutex;
    m_audioByteBuf = aByteBuf;
    m_outSampleRate = outSampleRate;
    m_audioOutBufCapacity = audioOutBufCapacity;
    m_genId = genId;
    // 新文件从零开始：输出尺寸请求清空，缩放上下文与缓冲也一并作废，
    // 由主线程重新 requestOutputSize()，解码线程在下一帧前重建。
    m_reqOutSize.store(0, std::memory_order_relaxed);
    outW.store(0, std::memory_order_relaxed);
    outH.store(0, std::memory_order_relaxed);
    if (m_sws) { sws_freeContext(m_sws); m_sws = nullptr; }
    if (m_outBuf) { av_freep(&m_outBuf); m_outBufSize = 0; }
    for (int i = 0; i < AV_NUM_DATA_POINTERS; ++i)
    {
        m_outData[i] = nullptr;
        m_outLinesize[i] = 0;
    }
    // 新播放开始时清除 stop / pause / seek 快进标志
    m_stopRequested.store(0, std::memory_order_relaxed);
    m_paused.store(0, std::memory_order_relaxed);
    m_seekTargetAbsMs.store(0, std::memory_order_relaxed);
    m_pauseCond.wakeAll();
}

// 主线程请求新的视频输出尺寸（窗口缩放时）。
// 只做一次原子写：解码线程在下一帧前读取并在自己的线程内重建 sws 上下文。
void VideoWorker::requestOutputSize(int w, int h)
{
    if (w <= 0 || h <= 0)
        return;
    // 宽高打包进一个 64 位量：保证读到的是成对的宽高，不会出现「新宽 + 旧高」
    const quint64 packed = (quint64(quint32(h)) << 32) | quint64(quint32(w));
    m_reqOutSize.store(packed, std::memory_order_relaxed);
}

// 在解码线程内重建视频缩放上下文与 RGB 输出缓冲。
// 必须与 sws_scale 在同一线程：否则主线程释放旧缓冲时解码线程可能还在用它。
bool VideoWorker::rebuildVideoSws(int srcW, int srcH, AVPixelFormat srcPixFmt,
                                  int newW, int newH)
{
    if (newW <= 0 || newH <= 0)
        return false;
    if (srcW <= 0 || srcH <= 0)
        return false;
    if (srcPixFmt == AV_PIX_FMT_NONE)
        return false;

    if (m_sws && outW.load(std::memory_order_relaxed) == newW
                 && outH.load(std::memory_order_relaxed) == newH
                 && m_swsSrcW == srcW && m_swsSrcH == srcH
                 && m_swsSrcFmt == srcPixFmt)
        return true;   // 输出尺寸与源参数都没变，复用现有上下文

    if (m_sws) { sws_freeContext(m_sws); m_sws = nullptr; }

    const int need = av_image_get_buffer_size(AV_PIX_FMT_RGB32, newW, newH, 1);
    if (need < 0)
    {
        qWarning() << "[VideoWorker] 输出缓冲大小计算失败";
        return false;
    }
    if (!m_outBuf || m_outBufSize < need)
    {
        av_freep(&m_outBuf);
        m_outBuf = (uint8_t *)av_malloc(need);
        m_outBufSize = m_outBuf ? need : 0;
    }
    if (!m_outBuf)
    {
        qWarning() << "[VideoWorker] 输出缓冲分配失败";
        return false;
    }

    av_image_fill_arrays(m_outData, m_outLinesize, m_outBuf,
                         AV_PIX_FMT_RGB32, newW, newH, 1);

    m_sws = sws_getContext(srcW, srcH, srcPixFmt,
                           newW, newH, AV_PIX_FMT_RGB32,
                           SWS_FAST_BILINEAR, nullptr, nullptr, nullptr);
    if (!m_sws)
    {
        qWarning() << "[VideoWorker] sws_getContext 失败";
        return false;
    }
    outW.store(newW, std::memory_order_relaxed);
    outH.store(newH, std::memory_order_relaxed);
    m_swsSrcW = srcW;
    m_swsSrcH = srcH;
    m_swsSrcFmt = srcPixFmt;
    return true;
}

// 释放解码线程持有的 sws 上下文与输出缓冲。
// 只能在解码线程已停止后调用。
void VideoWorker::releaseVideoResources()
{
    if (m_sws)    { sws_freeContext(m_sws); m_sws = nullptr; }
    if (m_outBuf) { av_freep(&m_outBuf); m_outBufSize = 0; }
    for (int i = 0; i < AV_NUM_DATA_POINTERS; ++i)
    {
        m_outData[i] = nullptr;
        m_outLinesize[i] = 0;
    }
    outW.store(0, std::memory_order_relaxed);
    outH.store(0, std::memory_order_relaxed);
    m_reqOutSize.store(0, std::memory_order_relaxed);
}

void VideoWorker::setSeekTarget(qint64 absMs)
{
    m_seekTargetAbsMs.store(absMs, std::memory_order_relaxed);
}

void VideoWorker::requestStop()
{
    m_stopRequested.store(1, std::memory_order_relaxed);
    // 唤醒可能休眠在暂停条件变量上的循环，以便其检测到 stop 并退出
    QMutexLocker locker(&m_mutex);
    m_pauseCond.wakeAll();
}

void VideoWorker::setContextRunId(quint64 runId)
{
    // 直接连接调用：只做一次原子写，让排队中的旧 doDecodeRun 在入口失效。
    m_contextRunId.store(runId, std::memory_order_release);
}

void VideoWorker::clearStopRequest()
{
    m_stopRequested.store(0, std::memory_order_relaxed);
}

void VideoWorker::setPaused(bool paused)
{
    m_paused.store(paused ? 1 : 0, std::memory_order_relaxed);
    QMutexLocker locker(&m_mutex);
    m_pauseCond.wakeAll();
}

void VideoWorker::updateGenId(int genId)
{
    QMutexLocker locker(&m_mutex);
    m_genId = genId;
}

bool VideoWorker::waitForDecodingStopped(unsigned long timeoutMs)
{
    QMutexLocker locker(&m_mutex);
    QElapsedTimer elapsed;
    elapsed.start();
    // 带 predicate 重检：QWaitCondition 可能虚假唤醒，单靠 wait() 的返回值
    // 会把「还没真正退出 doDecode」误判成「已停止」。
    while (m_running.load(std::memory_order_acquire) != 0)
    {
        const qint64 left = qint64(timeoutMs) - elapsed.elapsed();
        if (left <= 0)
            return false;
        if (!m_stoppedCond.wait(&m_mutex, static_cast<unsigned long>(left)))
            return false;
    }
    return true;
}

void VideoWorker::doDecodeRun(quint64 runId)
{
    // P0-4：任务世代校验。已排队但上下文已被替换/作废的旧任务在这里直接退出：
    // 不读任何上下文、不设置/清理共享状态，从根本上消除「旧任务用新上下文解码」。
    if (runId != m_contextRunId.load(std::memory_order_acquire))
        return;

    // 启动新一轮解码：标记运行中
    // 注意：不在此清除 stop 标志。若主线程已请求停止（如 clearFFmpegResources），
    // 则此处仍排队的 doDecode 会立即检测到 stop 并退出，避免访问已释放的资源。
    // stop 标志由 setContexts() 在新播放开始时清除。
    m_running.store(1, std::memory_order_relaxed);
    m_lastPtsMs = 0;
    // 任务开始时捕获世代：结束信号必须用它，不能结束时再读共享 m_genId
    int genIdAtStart = -1;
    {
        QMutexLocker locker(&m_mutex);
        genIdAtStart = m_genId;
    }

    // 本线程持有的数据包（与主线程解耦，避免跨线程共享所有权）
    AVPacket *pkt = av_packet_alloc();
    if (!pkt)
    {
        m_running.store(0, std::memory_order_relaxed);
        m_stoppedCond.wakeAll();
        emit decodingFinished(genIdAtStart);
        return;
    }

    // 播放时钟：从第一帧开始计时，用于音视频同步
    QElapsedTimer playClock;
    bool clockStarted = false;
    // 第一帧的 PTS（绝对值），用作同步基准。targetMs = ptsMs - firstPtsMs，
    // 这样无论 PTS 从 0 还是其他值开始（如 seek 后），等待时间都是相对偏移。
    qint64 firstPtsMs = -1;
    // 暂停期间累计的真实流逝时间（微秒），用于恢复播放后校正时钟，避免跳变
    qint64 pausedClockUs = 0;
    bool  wasPausedAtLoop = false;
    // 纯音频 PTS 帧调度（无视频帧时，视频分支的时钟不起作用）
    QElapsedTimer audioClock;
    bool audioClockStarted = false;
    qint64 audioFirstPtsMs = -1;
    qint64 audioPausedClockUs = 0;

    while (true)
    {
        if (m_stopRequested.load(std::memory_order_relaxed))
            goto stop_decode;
        // P0-4：上下文已被替换（换文件/停止）时立即退出，不再访问旧上下文
        if (runId != m_contextRunId.load(std::memory_order_acquire))
            goto stop_decode;

        // ---- 暂停处理：阻塞在条件变量上，直到被唤醒（继续/停止） ----
        if (m_paused.load(std::memory_order_relaxed) && !wasPausedAtLoop)
        {
            QMutexLocker locker(&m_mutex);
            qint64 pauseBegin = playClock.isValid() ? playClock.nsecsElapsed() / 1000 : 0;
            qint64 aPauseBegin = audioClock.isValid() ? audioClock.nsecsElapsed() / 1000 : 0;
            while (m_paused.load(std::memory_order_relaxed)
                   && !m_stopRequested.load(std::memory_order_relaxed))
            {
                m_pauseCond.wait(&m_mutex);
            }
            if (m_stopRequested.load(std::memory_order_relaxed))
                goto stop_decode;
            // 记下本次暂停持续的时间（视频时钟 + 音频时钟分别累计）
            qint64 pauseEnd = playClock.isValid() ? playClock.nsecsElapsed() / 1000 : 0;
            pausedClockUs += (pauseEnd - pauseBegin);
            qint64 aPauseEnd = audioClock.isValid() ? audioClock.nsecsElapsed() / 1000 : 0;
            audioPausedClockUs += (aPauseEnd - aPauseBegin);
            wasPausedAtLoop = true;
        }
        wasPausedAtLoop = false;

        if (!pFormatCtx)
            break;

        int ret = av_read_frame(pFormatCtx, pkt);
        if (ret < 0)
        {
            // 播放结束或 EOF：flush 解码器/重采样器，把内部缓存的尾帧/尾 PCM
            // 取出来；否则帧级多线程/B 帧下的最后若干帧会丢失。
            auto appendPcm = [&](const uint8_t *pcm, int nSamples) {
                const int bytes = av_samples_get_buffer_size(nullptr, AUDIO_OUT_CHANNELS,
                                                             nSamples, AUDIO_OUT_FORMAT, 1);
                if (bytes <= 0) return;
                QMutexLocker locker(m_audioMutex.get());
                const int buffered = m_audioByteBuf->size();
                if (buffered + bytes <= AUDIO_BUFFER_LIMIT_BYTES
                    || (bytes > AUDIO_BUFFER_LIMIT_BYTES && buffered == 0))
                    m_audioByteBuf->append(reinterpret_cast<const char *>(pcm), bytes);
            };
            auto drainVideo = [&]() {
                if (!pCodecCtx) return;
                avcodec_send_packet(pCodecCtx, nullptr);
                while (true)
                {
                    const int r = avcodec_receive_frame(pCodecCtx, pFrame);
                    if (r < 0) break;
                    if (pFrame->width > 0 && pFrame->height > 0
                        && (pFrame->width != srcW || pFrame->height != srcH
                            || pFrame->format != int(m_srcPixFmt)))
                    {
                        // 目标尺寸优先用主线程请求值：若整段没有帧走过正常路径
                        // （单帧/极短视频、seek 到结尾），outW/outH 还是 0，
                        // 用它们重建会永远出不了画。
                        const quint64 reqSize = m_reqOutSize.load(std::memory_order_relaxed);
                        int newW = outW.load(std::memory_order_relaxed);
                        int newH = outH.load(std::memory_order_relaxed);
                        if (reqSize != 0)
                        {
                            newW = int(reqSize & 0xffffffffu);
                            newH = int(reqSize >> 32);
                        }
                        if (rebuildVideoSws(pFrame->width, pFrame->height,
                                            AVPixelFormat(pFrame->format), newW, newH))
                        {
                            srcW = pFrame->width;
                            srcH = pFrame->height;
                            m_srcPixFmt = AVPixelFormat(pFrame->format);
                        }
                        else
                        {
                            continue;   // 重建失败：不能用旧 sws 配新帧
                        }
                    }
                    if (!m_sws || !m_outData[0]) continue;
                    sws_scale(m_sws, (const unsigned char * const *)pFrame->data,
                              pFrame->linesize, 0, srcH, m_outData, m_outLinesize);
                    QImage img((uchar *)m_outData[0],
                               outW.load(std::memory_order_relaxed),
                               outH.load(std::memory_order_relaxed),
                               QImage::Format_RGB32);
                    img = img.copy();
                    qint64 ptsMs = 0;
                    if (pFrame->pts != AV_NOPTS_VALUE && videoindex >= 0)
                    {
                        ptsMs = qint64(pFrame->pts
                                       * av_q2d(pFormatCtx->streams[videoindex]->time_base) * 1000);
                        if (ptsMs < 0) ptsMs = 0;
                    }
                    emit frameDecoded(img, ptsMs, m_genId);
                    if (ptsMs > 0) m_lastPtsMs = ptsMs;
                }
            };
            auto drainAudio = [&]() {
                if (!aCodecCtx) return;
                avcodec_send_packet(aCodecCtx, nullptr);
                while (true)
                {
                    const int r = avcodec_receive_frame(aCodecCtx, pAudioFrame);
                    if (r < 0) break;
                    if (!swr_ctx) continue;
                    int outCount = swr_get_out_samples(swr_ctx, pAudioFrame->nb_samples);
                    if (outCount <= 0 || outCount > m_audioOutBufCapacity)
                        outCount = m_audioOutBufCapacity;
                    const int len = swr_convert(swr_ctx, &audio_out_buffer, outCount,
                                                (const uint8_t **)pAudioFrame->data,
                                                pAudioFrame->nb_samples);
                    if (len > 0) appendPcm(audio_out_buffer, len);
                }
                if (swr_ctx)
                {
                    int outCount = swr_get_out_samples(swr_ctx, 0);
                    if (outCount <= 0 || outCount > m_audioOutBufCapacity)
                        outCount = m_audioOutBufCapacity;
                    const int len = swr_convert(swr_ctx, &audio_out_buffer, outCount, nullptr, 0);
                    if (len > 0) appendPcm(audio_out_buffer, len);
                }
            };
            drainVideo();
            drainAudio();
            break;
        }

        // seek 快进：AVSEEK_FLAG_BACKWARD 会定位到目标前的关键帧。
        // 目标前的包必须照常送进解码器（否则 P/B 帧没有参考帧，根本解不出画面），
        // 但解码结果不显示、不送音频输出、也不做实时帧调度，全速追上目标。
        // 用包 PTS 判断，音视频统一处理。
        bool fastForwarding = false;
        qint64 seekTarget = m_seekTargetAbsMs.load(std::memory_order_relaxed);
        if (seekTarget > 0)
        {
            if (pkt->pts == AV_NOPTS_VALUE)
            {
                // 无时间戳时无法判断，放弃快进以免永远卡住
                m_seekTargetAbsMs.store(0, std::memory_order_relaxed);
            }
            else if (pkt->stream_index >= 0
                     && pkt->stream_index < (int)pFormatCtx->nb_streams)
            {
                double secs = pkt->pts
                            * av_q2d(pFormatCtx->streams[pkt->stream_index]->time_base);
                qint64 pktMs = (qint64)(secs * 1000);
                fastForwarding = (pktMs < seekTarget);
                if (!fastForwarding)
                    m_seekTargetAbsMs.store(0, std::memory_order_relaxed);
            }
        }

        if (pkt->stream_index == videoindex)
        {
            // ====== 视频解码 ======
            ret = avcodec_send_packet(pCodecCtx, pkt);
            if (ret >= 0)
            {
                while (ret >= 0)
                {
                    ret = avcodec_receive_frame(pCodecCtx, pFrame);
                    if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) break;
                    if (ret < 0)
                    {
                        { char errbuf[128]; av_strerror(ret, errbuf, sizeof(errbuf));
                        qWarning() << "[VideoWorker] 视频解码失败:" << errbuf; }
                        break;
                    }

                    if (fastForwarding)
                    {
                        // 快进：帧已解码（为后续 P/B 帧建立参考），但不显示、不等待
                        if (m_stopRequested.load(std::memory_order_relaxed))
                            goto stop_decode;
                        continue;
                    }

                    // ---- 输出尺寸可能已被主线程改变（窗口缩放）----
                    // 解码线程在自己的线程内重建 sws 上下文与输出缓冲：
                    // 既保证新帧按新尺寸输出，也不会出现「主线程释放旧缓冲、
                    // 解码线程还在 sws_scale」的 use-after-free。
                    const quint64 reqSize = m_reqOutSize.load(std::memory_order_relaxed);
                    // 源分辨率/像素格式也可能在播放中变化（TS 自适应、拼接片段）：
                    // 每帧与解码器当前帧对齐，变化时重建 sws。否则会用打开时的旧
                    // srcH/旧源格式读 pFrame->data（越界读/花屏）；打开时 pix_fmt
                    // 为 NONE 的码流也能在首帧到达后恢复出画。
                    const bool bSrcChanged =
                        (pFrame->width > 0 && pFrame->height > 0
                         && (pFrame->width != srcW || pFrame->height != srcH
                             || pFrame->format != int(m_srcPixFmt)));
                    if (reqSize != 0)
                    {
                        const int reqW = int(reqSize & 0xffffffffu);
                        const int reqH = int(reqSize >> 32);
                        if (bSrcChanged
                         || reqW != outW.load(std::memory_order_relaxed)
                         || reqH != outH.load(std::memory_order_relaxed))
                        {
                            // 源参数只在重建成功后才提交：失败时保留旧缓存，
                            // 下一帧仍会判定"源变了"并重试；本帧直接丢弃，
                            // 避免拿旧 sws 去缩放新分辨率的帧。
                            const int nNewSrcW = bSrcChanged ? pFrame->width : srcW;
                            const int nNewSrcH = bSrcChanged ? pFrame->height : srcH;
                            const AVPixelFormat newFmt =
                                bSrcChanged ? AVPixelFormat(pFrame->format) : m_srcPixFmt;
                            if (!rebuildVideoSws(nNewSrcW, nNewSrcH, newFmt, reqW, reqH))
                                continue;
                            srcW = nNewSrcW;
                            srcH = nNewSrcH;
                            m_srcPixFmt = newFmt;
                        }
                    }
                    else if (bSrcChanged)
                    {
                        continue;   // 还没有可用的输出尺寸：不能拿旧 sws 配新源参数
                    }

                    if (!m_sws || !m_outData[0])
                        continue;   // 缩放上下文不可用（分配失败）：跳过该帧

                    // 像素格式转换 + 直接缩放到目标尺寸（保持宽高比由 sws 上下文保证）
                    sws_scale(m_sws, (const unsigned char* const*)pFrame->data,
                              pFrame->linesize, 0, srcH,
                              m_outData, m_outLinesize);

                    // 构建 QImage（数据已为目标尺寸 outW x outH）
                    QImage img((uchar*)m_outData[0],
                               outW.load(std::memory_order_relaxed),
                               outH.load(std::memory_order_relaxed),
                               QImage::Format_RGB32);
                    img = img.copy(); // 深拷贝，安全传递到主线程

                    // 计算 PTS
                    qint64 ptsMs = 0;
                    if (pFrame->pts != AV_NOPTS_VALUE)
                    {
                        double secs = pFrame->pts * av_q2d(pFormatCtx->streams[videoindex]->time_base);
                        ptsMs = (qint64)(secs * 1000);
                        if (ptsMs < 0) ptsMs = 0;
                    }

                    emit frameDecoded(img, ptsMs, m_genId);

                    if (ptsMs > 0)
                        m_lastPtsMs = ptsMs;

                    // === 帧调度：基于 PTS 的播放时钟同步（不阻塞 UI 主线程） ===
                    if (!clockStarted)
                    {
                        playClock.start();
                        firstPtsMs = ptsMs;  // 记录第一帧 PTS 作为同步基准
                        clockStarted = true;
                    }

                    // 当前播放位置 = 真实流逝时间刨去暂停期间
                    qint64 clockUs = playClock.nsecsElapsed() / 1000 - pausedClockUs;
                    qint64 clockMs = clockUs / 1000;
                    // 目标时间 = 相对于第一帧的 PTS 偏移（避免 seek 后 PTS 绝对值过大导致 sleep 几十秒）
                    qint64 targetMs = ptsMs - firstPtsMs;

                    if (targetMs > clockMs)
                    {
                        // 提前了：等待到目标时刻（用 usleep 提高精度）
                        qint64 waitUs = (targetMs - clockMs) * 1000;
                        // 分片等待以便及时响应 stop/pause，但保持足够精度
                        while (waitUs > 0)
                        {
                            if (m_stopRequested.load(std::memory_order_relaxed))
                                goto stop_decode;
                            if (m_paused.load(std::memory_order_relaxed))
                                break; // 暂停已置位，回到外层暂停处理
                            qint64 chunk = qMin<qint64>(waitUs, 2000); // 2ms 一片
                            QThread::usleep((unsigned long)chunk);
                            waitUs -= chunk;
                        }
                    }
                    // else: 已经落后（ptsMs <= clockMs），不等待直接解码下一帧（追赶）

                    // 若等待中检测到暂停，立即回到外层循环进入暂停处理
                    if (m_paused.load(std::memory_order_relaxed))
                        break;
                }
            }
        }
        else if (audioindex >= 0 && pkt->stream_index == audioindex)
        {
            // ====== 音频解码 ======
            ret = avcodec_send_packet(aCodecCtx, pkt);
            if (ret >= 0)
            {
                while (ret >= 0)
                {
                    ret = avcodec_receive_frame(aCodecCtx, pAudioFrame);
                    if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) break;
                    if (ret < 0)
                    {
                        { char errbuf[128]; av_strerror(ret, errbuf, sizeof(errbuf));
                        qWarning() << "[VideoWorker] 音频解码失败:" << errbuf; }
                        break;
                    }

                    if (fastForwarding)
                    {
                        // 快进：音频不写入缓冲、不做调度、不更新进度
                        if (m_stopRequested.load(std::memory_order_relaxed))
                            goto stop_decode;
                        continue;
                    }

                    if (swr_ctx)
                    {
                        // 使用 swr_get_out_samples 获取含内部延迟的上限输出样本数，
                        // 并以实际缓冲区容量为上限，避免 swr_convert 写入超出缓冲区
                        int out_count = swr_get_out_samples(swr_ctx, pAudioFrame->nb_samples);
                        if (out_count <= 0 || out_count > m_audioOutBufCapacity)
                            out_count = m_audioOutBufCapacity;

                        int len = swr_convert(swr_ctx, &audio_out_buffer, out_count,
                                              (const uint8_t **)pAudioFrame->data, pAudioFrame->nb_samples);
                        if (len > 0)
                        {
                            // 输出已重采样为 stereo (2ch S16)，每样本 2 字节
                            int dst_bufsize = av_samples_get_buffer_size(nullptr, AUDIO_OUT_CHANNELS,
                                                                         len, AUDIO_OUT_FORMAT, 1);
                            if (dst_bufsize > 0)
                            {
                                // 非阻塞追加：缓冲有空间则追加音频数据，否则丢弃当前块。
                                // 不在此处 sleep——否则会阻塞同一循环中的视频包读取和解码，
                                // 导致视频帧卡顿。音频 pacing 由主线程消费速率自然控制。
                                QMutexLocker locker(m_audioMutex.get());
                                int buffered = m_audioByteBuf->size();
                                if (buffered + dst_bufsize <= AUDIO_BUFFER_LIMIT_BYTES
                                    // 单个音频块超过上限时，缓冲为空也允许写入（否则永远无法播放）
                                    || (dst_bufsize > AUDIO_BUFFER_LIMIT_BYTES && buffered == 0))
                                {
                                    m_audioByteBuf->append(
                                        reinterpret_cast<const char *>(audio_out_buffer), dst_bufsize);
                                }
                                // 缓冲已满 → 丢弃当前块（demux 快于实时时正常限流）
                            }
                        }
                    }
                    // 纯音频播放（无视频流）时，用音频 PTS 驱动进度显示与自动停止，
                    // 否则 onFrameDecoded 因无视频帧永不触发，进度无法推进。
                    if (videoindex < 0)
                    {
                        qint64 aptsMs = 0;
                        if (pAudioFrame->pts != AV_NOPTS_VALUE)
                        {
                            double secs = pAudioFrame->pts * av_q2d(pFormatCtx->streams[audioindex]->time_base);
                            aptsMs = (qint64)(secs * 1000);
                            if (aptsMs < 0) aptsMs = 0;
                        }

                        // === 纯音频帧调度：模拟视频时钟节奏，按实时速率消费音频包 ===
                        // 无视频帧时，视频分支的 playClock 不起作用，解码器会全速运行导致
                        // 音频缓冲瞬间爆满 → 后续音频被丢弃 → 播放立即结束。
                        // 此处引入独立的音频时钟，确保解码与播放同步。
                        if (!audioClockStarted)
                        {
                            audioClock.start();
                            audioFirstPtsMs = aptsMs;  // 记录首帧 PTS 作为基准
                            audioClockStarted = true;
                        }

                        if (aptsMs > 0)
                        {
                            // 当前音频播放位置 = 真实流逝时间刨去暂停期间
                            qint64 aclockUs = audioClock.nsecsElapsed() / 1000 - audioPausedClockUs;
                            qint64 aclockMs = aclockUs / 1000;
                            qint64 atargetMs = aptsMs - audioFirstPtsMs;

                            if (atargetMs > aclockMs)
                            {
                                // 提前了：等待到目标时刻（分片等待以响应 stop/pause）
                                qint64 awaitUs = (atargetMs - aclockMs) * 1000;
                                while (awaitUs > 0)
                                {
                                    if (m_stopRequested.load(std::memory_order_relaxed))
                                        goto stop_decode;
                                    if (m_paused.load(std::memory_order_relaxed))
                                        break;
                                    qint64 chunk = qMin<qint64>(awaitUs, 2000);
                                    QThread::usleep((unsigned long)chunk);
                                    awaitUs -= chunk;
                                }
                            }
                            // 若等待中检测到暂停，跳出内层循环回到外层暂停处理
                            if (m_paused.load(std::memory_order_relaxed))
                                break;
                        }

                        emit audioPtsUpdated(aptsMs, m_genId);
                    }
                }
            }
        }

        av_packet_unref(pkt);

        if (m_stopRequested.load(std::memory_order_relaxed))
            break;
    }

stop_decode:
    {
        av_packet_free(&pkt);
        {
            QMutexLocker locker(&m_mutex);
            // 只有当前世代的运行任务才能清理共享的 stop/pause 标志。
            // 旧任务若在这里清标志，会让后续排队任务「越过」停止检查（P0-4）。
            if (runId == m_contextRunId.load(std::memory_order_acquire))
            {
                m_stopRequested.store(0, std::memory_order_relaxed);
                m_paused.store(0, std::memory_order_relaxed);
            }
            m_running.store(0, std::memory_order_relaxed);
            m_stoppedCond.wakeAll();
        }
        emit decodingFinished(genIdAtStart);
    }
}

// ============================================================
// MainWindow 实现
// ============================================================

MainWindow::MainWindow(QWidget *parent)
    : QMainWindow(parent)
    , ui(new Ui::MainWindow)
    , audioOutput(nullptr)
    , streamOut(nullptr)
    , m_bPaused(false)
    , m_videoThread(nullptr)
    , m_videoWorker(nullptr)
{
    ui->setupUi(this);

    // 初始化音频通道布局
    av_channel_layout_default(&out_ch_layout, AUDIO_OUT_CHANNELS);

    ui->progressSlider->setRange(0, 100);
    ui->progressSlider->setEnabled(false);

    // 设置播放/暂停按钮初始状态
    ui->playPauseBtn->setText("⏸");

    timer = new QTimer(this);
    timer->setTimerType(Qt::PreciseTimer);
    connect(timer, &QTimer::timeout, this, &MainWindow::timeCallback);

    // 创建视频解码线程。
    // P0-5：**不能**把它挂成 MainWindow 的子对象：停止失败时析构函数提前 return
    // 也阻止不了 QObject 基类删除子对象，等于删除一个仍在运行的 QThread。
    // 现在由 MainWindow 显式管理，且只有确认线程退出后才会 delete。
    m_videoThread = new QThread();
    m_videoWorker = new VideoWorker();
    m_videoWorker->moveToThread(m_videoThread);

    connect(m_videoWorker, &VideoWorker::frameDecoded,
            this, &MainWindow::onFrameDecoded, Qt::QueuedConnection);
    connect(m_videoWorker, &VideoWorker::audioPtsUpdated,
            this, &MainWindow::onAudioPtsUpdated, Qt::QueuedConnection);
    connect(m_videoWorker, &VideoWorker::decodingFinished,
            this, &MainWindow::onDecodingFinished, Qt::QueuedConnection);

    m_videoThread->start();
}

// 诊断用：解码线程当前实际使用的视频输出尺寸
QSize MainWindow::decodedOutputSize() const
{
    if (!m_videoWorker)
        return QSize();
    return QSize(m_videoWorker->currentOutW(), m_videoWorker->currentOutH());
}

void MainWindow::timeCallback(void)
{
    // 1. 优先处理 seek
    if (m_bSeekPending)
    {
        m_bSeekPending = false;
        qint64 target = m_nTargetMs;
        m_nTargetMs = 0;
        doSeek(target);
    }

    // 2. 音频缓存播放（线程安全）
    if (audioOutput && streamOut && audioOutput->state() != QAudio::StoppedState
     && audioOutput->state() != QAudio::SuspendedState)
    {
        QMutexLocker locker(m_audioMutex.get());
        int writeBytes = qMin(byteBuf->length(), audioOutput->bytesFree());
        if (writeBytes > 0)
        {
            // P1-20：只移除**实际写入**的字节。旧实现无视 write() 返回值，
            // 短写/零写入时也会把计划写入的整段 PCM 丢掉（表现为爆音、断音）。
            const qint64 written = streamOut->write(byteBuf->constData(), writeBytes);
            if (written > 0)
            {
                if (written < byteBuf->size())
                    byteBuf->remove(0, int(written));
                else
                    byteBuf->clear();
            }
            // written <= 0：设备暂时写不进去（或出错），保留数据下一拍重试，
            // 不能丢弃；持续错误由设备状态/错误信号反映。
        }
    }

    // 3. 更新 UI 显示
    updateProgressDisplay();
}

void MainWindow::onFrameDecoded(QImage img, qint64 ptsMs, int genId)
{
    if (!m_bPlaying || m_bPaused)
        return;

    // 过滤 seek 前的旧帧信号：只有当 genId 与当前 m_genCounter 一致时，才更新进度条和画面
    if (genId != m_genCounter)
        return;

    QPixmap temp = QPixmap::fromImage(img);
    if (!temp.isNull())
    {
        // 画面尺寸与当前目标不一致（窗口刚缩放，解码线程还没切换输出尺寸）：
        // 直接按目标尺寸缩放，避免出现画面尺寸跳变。
        if (!m_curVideoOutSize.isEmpty() && temp.size() != m_curVideoOutSize)
            temp = temp.scaled(m_curVideoOutSize, Qt::KeepAspectRatio,
                               Qt::SmoothTransformation);
        ui->videoLabel->setPixmap(temp);
    }

    if (ptsMs > 0)
    {
        // 绝对 PTS -> 相对时间轴（MPEG-TS / MP3 的 PTS 起点非 0）
        qint64 relMs = ptsMs - m_nStartMs;
        if (relMs < 0) relMs = 0;
        // AVSEEK_FLAG_BACKWARD 会先解出目标前的关键帧；在追上目标之前
        // 保持进度条在用户选中的位置，避免「拖了又弹回开头」。
        if (m_nSeekTargetMs > 0 && relMs + 500 < m_nSeekTargetMs)
            return;
        m_nSeekTargetMs = 0;
        m_nCurrentMs = qMin(relMs, m_nDurationMs);
    }
}

void MainWindow::onDecodingFinished(int genId)
{
    // worker 已退出 doDecode：此前因等待超时而挂起的资源释放现在可以安全执行。
    // 必须放在 genId 过滤之前，否则旧世代的信号会让这次清理永远不发生。
    if (m_bCleanupPending)
    {
        clearFFmpegResources(true);
        return;
    }

    // 过滤过期的信号：只有当 genId 与当前 m_genCounter 一致时，才处理
    if (genId != m_genCounter)
        return;

    // 正常播放结束（非暂停/非拖动/非seek）
    if (m_bPlaying && !m_bPaused && !m_bUserDragging && !m_bSeekPending)
    {
        m_bPlaying = false;
        m_bPaused = false;
        updatePlayPauseIcon();

        // EOF 时 byteBuf 里可能还有最后一拍 PCM 未写出（timeCallback 才消费），
        // 先排空再停 timer，避免音频尾部被截断。
        if (audioOutput && streamOut
            && audioOutput->state() != QAudio::StoppedState
            && audioOutput->state() != QAudio::SuspendedState)
        {
            QMutexLocker locker(m_audioMutex.get());
            if (!byteBuf->isEmpty())
            {
                qint64 off = 0;
                while (off < byteBuf->size())
                {
                    const qint64 n = streamOut->write(byteBuf->constData() + off, byteBuf->size() - off);
                    if (n <= 0) break;
                    off += n;
                }
                if (off > 0) byteBuf->remove(0, int(off));
                if (off < 0) qWarning() << "[EOF] 尾部 PCM 写入音频设备失败";
                else if (!byteBuf->isEmpty())
                    qWarning() << "[EOF] 尾部 PCM 部分未写入，丢弃" << byteBuf->size() << "字节";
            }
        }

        if (timer->isActive())
            timer->stop();
    }
}

void MainWindow::onAudioPtsUpdated(qint64 ptsMs, int genId)
{
    // 纯音频播放：通过音频 PTS 更新进度（替代 onFrameDecoded 的视频 PTS）
    if (!m_bPlaying || m_bPaused)
        return;

    // 过滤 seek 前的旧信号
    if (genId != m_genCounter)
        return;

    if (ptsMs > 0)
    {
        // 绝对 PTS -> 相对时间轴（MPEG-TS / MP3 的 PTS 起点非 0）
        qint64 relMs = ptsMs - m_nStartMs;
        if (relMs < 0) relMs = 0;
        // AVSEEK_FLAG_BACKWARD 会先解出目标前的关键帧；在追上目标之前
        // 保持进度条在用户选中的位置，避免「拖了又弹回开头」。
        if (m_nSeekTargetMs > 0 && relMs + 500 < m_nSeekTargetMs)
            return;
        m_nSeekTargetMs = 0;
        m_nCurrentMs = qMin(relMs, m_nDurationMs);
    }
}

void MainWindow::resizeEvent(QResizeEvent *e)
{
    // 必须调用基类实现：QMainWindow::resizeEvent 负责菜单栏/工具栏/停靠窗口的重新布局
    QMainWindow::resizeEvent(e);

    // resize 事件到达时，布局可能还没按新尺寸重新计算，
    // 因此把「按新尺寸更新视频输出」推迟到事件循环的下一轮统一处理：
    // 既能拿到最终的画面区尺寸，也能把拖动窗口时的连续 resize 合并成一次。
    if (!m_resizeUpdatePending)
    {
        m_resizeUpdatePending = true;
        QTimer::singleShot(0, this, &MainWindow::updateVideoOutputSize);
    }
}

// 按当前画面区尺寸重算视频输出尺寸，并让解码线程切换到新尺寸。
// 窗口缩放后必须调用：否则视频画面会一直停留在打开文件时的尺寸（不跟随界面）。
void MainWindow::updateVideoOutputSize()
{
    m_resizeUpdatePending = false;

    if (!pCodecCtx || videoindex < 0 || !m_videoWorker)
        return;                       // 未打开文件 / 纯音频：无视频画面可调

    // 强制布局按当前窗口尺寸重新计算，保证下面读到的是最终的画面区尺寸
    if (ui->mainLayout)
        ui->mainLayout->activate();

    const QSize areaSize = ui->videoLabel->size();
    if (areaSize.width() <= 0 || areaSize.height() <= 0)
        return;

    const QSize outSize = computeAspectRatioSize(pCodecCtx->width, pCodecCtx->height,
                                                 areaSize.width(), areaSize.height());
    if (outSize.isEmpty() || outSize == m_curVideoOutSize)
        return;

    m_curVideoOutSize = outSize;

    // 1) 通知解码线程：后续帧按新尺寸输出（解码线程内部重建 sws，线程安全）
    m_videoWorker->requestOutputSize(outSize.width(), outSize.height());

    // 2) 立即把当前画面缩放到新尺寸：
    //    暂停 / 播放结束（不会再有新帧到来）时，这是唯一的更新途径；
    //    播放中则会被下一帧覆盖，避免出现「画面卡在旧尺寸」的跳变。
    const QPixmap current = ui->videoLabel->pixmap();
    if (!current.isNull())
    {
        const QPixmap scaled = current.scaled(outSize, Qt::KeepAspectRatio,
                                               Qt::SmoothTransformation);
        ui->videoLabel->setPixmap(scaled);
    }
}

bool MainWindow::stopWorkerAndWait(unsigned long timeoutMs)
{
    if (!m_videoWorker)
        return true;
    // P1-18：先置中断标志，让阻塞中的 FFmpeg I/O 尽快返回；再请求停止。
    m_ioInterrupt.store(1, std::memory_order_relaxed);
    // 请求停止（DirectConnection 设置原子标志并唤醒暂停条件变量）
    QMetaObject::invokeMethod(m_videoWorker, "requestStop", Qt::DirectConnection);
    // 阻塞等待 worker 退出 doDecode（条件变量替代旧的忙等待轮询）。
    // 返回 false 表示超时、worker 可能仍在访问 FFmpeg 上下文，调用方不得立即释放。
    return m_videoWorker->waitForDecodingStopped(timeoutMs);
}

// P0-4：推进播放世代。worker 切换上下文/停止时都要调用：
// 已在队列里等待执行的旧 doDecodeRun 会在入口发现 runId 不匹配并直接退出。
void MainWindow::invalidateDecodeRun()
{
    ++m_runId;
    m_ioInterrupt.store(1, std::memory_order_relaxed);
    if (m_videoWorker)
    {
        QMetaObject::invokeMethod(m_videoWorker, "setContextRunId", Qt::DirectConnection,
                                  Q_ARG(quint64, m_runId));
    }
}

void MainWindow::queueDecode(quint64 runId)
{
    if (!m_videoWorker)
        return;
    m_ioInterrupt.store(0, std::memory_order_relaxed);
    QMetaObject::invokeMethod(m_videoWorker, "doDecodeRun", Qt::QueuedConnection,
                              Q_ARG(quint64, runId));
}

// 刷新画面区：
// 1) 必须先清掉上一个文件残留的 pixmap —— 纯音频文件（无视频流）打开后，
//    永远不会有新的视频帧到来，上一个视频的最后一帧就会一直停留在画面上；
// 2) 纯音频文件没有画面，给出提示文字，避免用户误以为加载失败。
// 注意顺序：QLabel::setPixmap() 会清除已设置的文字，setText() 也会清除 pixmap，
// 因此必须先 setPixmap(QPixmap()) 再 setText()。
void MainWindow::clearVideoPicture()
{
    ui->videoLabel->setPixmap(QPixmap());
    ui->videoLabel->setText(QString());
}

void MainWindow::refreshVideoArea()
{
    clearVideoPicture();
    if (m_bAudioOnly)
        ui->videoLabel->setText(QStringLiteral("纯音频文件，无视频画面"));
}

void MainWindow::clearContent()
{
    // 先作废当前世代并落下播放标志：即使停止线程超时，排队中的旧帧也不能再画回，
    // 播放图标也不能停在"播放中"（m_bPlaying 只由这里和 clearFFmpegResources 复位，
    // 后者不刷新图标）。
    ++m_genCounter;
    m_bPlaying = false;
    m_bPaused = false;
    updatePlayPauseIcon();

    // 主程序在读文件失败或 0 字节时会送 (nullptr, 0)。此时必须停掉仍在运行的
    // 解码线程与音频输出，否则上一个文件会在后台继续播放/发声。
    stopPlayback();

    // clearFFmpegResources() 已把 m_bAudioOnly 复位为 false，这里统一清空画面，
    // 保证不残留上一个文件的最后一帧。
    clearVideoPicture();
    ui->progressSlider->setRange(0, 100);
    ui->progressSlider->setValue(0);
    ui->progressSlider->setEnabled(false);
    ui->timeLabel->setText("0:00 / 0:00");

    m_nCurrentMs = 0;
    m_nDurationMs = 0;
    m_nStartMs = 0;
    m_nTargetMs = 0;
    m_nSeekTargetMs = 0;
    m_bSeekPending = false;
    m_bUserDragging = false;
    updatePlayPauseIcon();
}

// ============================================================
// 打开失败的诊断与呈现（接口 v6）
//
// 修复前的行为：showVideo() 的每个失败分支只写一条 qWarning 然后 return -1，
// 宿主拿到 false 后统一显示「插件无法显示该文件：audio.wav」。于是
//   * 系统没有可用的音频输出设备（本机：扬声器未连接 / 被禁用）
//   * 文件根本不是媒体文件、已被截断
//   * 插件自带的 FFmpeg 不含该编码的解码器
// 在界面上长得一模一样 —— 界面显示的信息是错的。
// 现在每个出口都给出原因：一句话给宿主（状态栏），多行详细版留在画面区。
// ============================================================

int MainWindow::failOpen(const QString &sShortReason, const QString &sDetail)
{
    m_sLastError = sShortReason.trimmed();
    m_sFailureDetail = m_sLastError;
    if (!sDetail.isEmpty())
        m_sFailureDetail += QLatin1Char('\n') + sDetail;
    qWarning() << "[ShowVideo] 打开失败:" << m_sLastError
               << (sDetail.isEmpty() ? QStringLiteral("") : QStringLiteral("| ") + sDetail);
    clearFFmpegResources();
    return -1;
}

void MainWindow::clearLastError()
{
    m_sLastError.clear();
    m_sFailureDetail.clear();
}

void MainWindow::showFailurePage()
{
    const QString sText = m_sFailureDetail.trimmed().isEmpty() ? m_sLastError : m_sFailureDetail;
    clearVideoPicture();
    if (sText.isEmpty())
        return;

    // 画面区是黑底白字：第一行当标题，其余行当正文（文件信息 + 建议 + 技术细节）。
    const QStringList lines = sText.split(QLatin1Char('\n'));
    QString sHtml;
    bool bFirst = true;
    for (const QString &sLine : lines)
    {
        const QString s = sLine.trimmed().toHtmlEscaped();
        if (s.isEmpty())
            continue;
        sHtml += bFirst ? QStringLiteral("<h3>%1</h3>").arg(s)
                        : QStringLiteral("<p>%1</p>").arg(s);
        bFirst = false;
    }
    ui->videoLabel->setWordWrap(true);
    ui->videoLabel->setText(sHtml);
}

// 秒 -> 进度条/失败页共用的时间文本（不在这里做 locale 处理，保持 ASCII 冒号）
qint64 MainWindow::probeDurationMs(AVFormatContext *pCtx, AVStream *vstream, AVStream *astream) const
{
    if (pCtx == nullptr)
        return 0;

    // 容器 -> 流 -> 按比特率/文件大小估算
    qint64 nMs = (pCtx->duration > 0) ? (pCtx->duration / 1000) : 0;
    AVStream *durStream = (vstream != nullptr) ? vstream : astream;
    if (nMs <= 0 && durStream != nullptr && durStream->duration > 0)
        nMs = (qint64)(durStream->duration * av_q2d(durStream->time_base) * 1000);
    if (nMs <= 0 && pCtx->bit_rate > 0)
    {
        // 按路径打开时 FFmpeg 自建的是 pFormatCtx->pb，m_avioCtx 为 nullptr；
        // 内存通道时 pFormatCtx->pb 就是 m_avioCtx。统一用 pb 两种通道都有效，
        // 否则大文件按路径打开且容器无时长时会退化为兜底的 60000ms。
        const int64_t nFileSize = (pCtx->pb != nullptr) ? avio_size(pCtx->pb) : -1;
        if (nFileSize > 0)
            nMs = (qint64)(nFileSize * 8.0 * 1000.0 / pCtx->bit_rate);
    }
    return nMs;
}

// 失败页用的文件信息：封装 / 音频编码 / 采样率 / 声道 / 大小 / 时长
QString MainWindow::sourceSummary(AVFormatContext *pCtx, AVStream *astream) const
{
    if (pCtx == nullptr)
        return QString();

    QStringList parts;
    if (pCtx->iformat != nullptr)
    {
        const char *pName = (pCtx->iformat->long_name != nullptr) ? pCtx->iformat->long_name
                                                                  : pCtx->iformat->name;
        if (pName != nullptr)
            parts << QString::fromUtf8(pName);
    }
    if (astream != nullptr && astream->codecpar != nullptr)
    {
        parts << QString::fromUtf8(avcodec_get_name(astream->codecpar->codec_id));
        if (astream->codecpar->sample_rate > 0)
            parts << tr("%1 Hz").arg(astream->codecpar->sample_rate);
        const int nCh = astream->codecpar->ch_layout.nb_channels;
        if (nCh > 0)
            parts << tr("%1 声道").arg(nCh);
    }
    const int64_t nSize = (pCtx->pb != nullptr) ? avio_size(pCtx->pb) : -1;
    if (nSize > 0)
        parts << tr("%1 MB").arg(nSize / 1024.0 / 1024.0, 0, 'f', 2);
    const qint64 nDur = probeDurationMs(pCtx, nullptr, astream);
    if (nDur > 0)
        parts << tr("时长 %1").arg(formatClock(nDur));
    return parts.join(QStringLiteral(" / "));
}

bool MainWindow::startAudioOutput(const QAudioFormat &fmt, AVStream *astream,
                                  QString *psShort, QString *psDetail)
{
    Q_ASSERT(psShort != nullptr && psDetail != nullptr);
    psShort->clear();
    psDetail->clear();

#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
    // 不能拿 QMediaDevices 的查询结果当"没有设备"的判据：
    //   1) defaultAudioOutput() 可能为空，但 audioOutputs() 里明明有可用设备
    //      （系统默认端点未设置/被拔出、后端初始化时序等）；
    //   2) isFormatSupported() 也不可靠：Qt 6.8 的 Windows 后端对 44100Hz/2ch/Int16
    //      返回 false，而同一格式的 QAudioSink::start() 实测能正常出声。
    // 这里只在"枚举结果也为空"时才报"没有设备"，格式是否可用交给 start() 判定。
    QList<QAudioDevice> outs = QMediaDevices::audioOutputs();
    QAudioDevice dev = QMediaDevices::defaultAudioOutput();
    if (dev.isNull())
    {
        for (const QAudioDevice &cand : outs)
        {
            if (!cand.isNull()) { dev = cand; break; }
        }
        if (!dev.isNull())
            qWarning() << "[Audio] 默认输出设备为空，回退到:" << dev.description();
    }
    if (dev.isNull())
    {
        diagnoseAudioFailure(fmt, kAudioNoDevice, astream, psShort, psDetail);
        return false;
    }
    audioOutput = new AudioOutputDevice(dev, fmt);
#else
    audioOutput = new AudioOutputDevice(fmt);
#endif
    audioOutput->setVolume(m_nVolume / 100.0f);
    streamOut = audioOutput->start();
    if (streamOut != nullptr)
        return true;

    const int nErr = int(audioOutput->error());
    diagnoseAudioFailure(fmt, nErr, astream, psShort, psDetail);
    // 启动失败的对象不能留着：state 停在 StoppedState，下次 start() 也不可用；
    // 留着还会让 timeCallback 的条件判断误以为音频通道已就绪。
    delete audioOutput;
    audioOutput = nullptr;
    streamOut = nullptr;
    return false;
}

void MainWindow::diagnoseAudioFailure(const QAudioFormat &fmt, int nErr, AVStream *astream,
                                      QString *psShort, QString *psDetail) const
{
    QString sReason;      // 一句话（statusBar / 宿主提示）
    QStringList details;  // 多行：现象 + 文件信息 + 建议 + 技术细节
    const QString sFileInfo = sourceSummary(pFormatCtx, astream);

#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
    const QList<QAudioDevice> outs = QMediaDevices::audioOutputs();
    QAudioDevice def = QMediaDevices::defaultAudioOutput();
    if (def.isNull() && !outs.isEmpty())
        def = outs.first();   // 与 startAudioOutput() 的回退口径一致，提示别写"未知设备"

    if (nErr == kAudioNoDevice)
    {
        sReason = tr("系统中没有可用的音频输出设备");
        details << tr("文件本身能正常解析（%1），问题出在系统的声音输出上。").arg(sFileInfo)
                << tr("请连接耳机/扬声器，或在「Windows 设置 → 系统 → 声音」里启用一个输出设备，然后重新打开此文件。")
                << tr("技术详情：QMediaDevices 枚举到 %1 个音频输出设备，默认设备为空；"
                      "若系统里确有设备，请检查 Qt 多媒体后端插件（multimedia/windowsmediaplugin.dll）是否随程序部署。")
                        .arg(outs.size());
    }
    else if (nErr == kAudioFormatUnsupported)
    {
        const QAudioFormat pref = def.preferredFormat();
        sReason = tr("音频输出设备「%1」不支持 %2 Hz / %3 声道 / 16 位 PCM")
                      .arg(def.description()).arg(fmt.sampleRate()).arg(fmt.channelCount());
        details << tr("文件本身能正常解析（%1），问题出在音频格式与输出设备的匹配上。").arg(sFileInfo)
                << tr("该设备的首选格式是 %1 Hz / %2 声道；播放器固定按 %3 Hz / %4 声道 / 16 位 PCM 输出。")
                        .arg(pref.sampleRate()).arg(pref.channelCount())
                        .arg(fmt.sampleRate()).arg(fmt.channelCount())
                << tr("请在「Windows 设置 → 系统 → 声音」里把支持该格式的设备设为默认设备，或换一副耳机/扬声器后重新打开此文件。")
                << tr("技术详情：QAudioDevice::isFormatSupported() 返回 false。");
    }
    else
    {
        sReason = tr("音频输出设备「%1」启动失败（QAudio::%2，错误码 %3）")
                      .arg(def.isNull() ? tr("未知设备") : def.description())
                      .arg(QString::fromLatin1(audioErrorName(nErr))).arg(nErr);
        details << tr("文件本身能正常解析（%1），问题出在音频输出设备上。").arg(sFileInfo)
                << tr("可能原因：设备被其它程序独占、设备已拔出、驱动异常，或 Windows 音频服务没有运行。")
                << tr("可在「Windows 设置 → 系统 → 声音」里换一个输出设备后重新打开此文件。")
                << tr("技术详情：QAudioSink::start() 返回空，error=%1（QAudio::%2）。")
                        .arg(nErr).arg(QString::fromLatin1(audioErrorName(nErr)));
    }
#else
    sReason = tr("音频输出设备启动失败（QAudio::%1，错误码 %2）")
                  .arg(QString::fromLatin1(audioErrorName(nErr))).arg(nErr);
    details << tr("文件本身能正常解析（%1），问题出在音频输出设备上。").arg(sFileInfo)
            << tr("请检查系统声音输出设备是否已连接/启用后重新打开此文件。")
            << tr("技术详情：QAudioOutput::start() 返回空，error=%1（QAudio::%2）。")
                    .arg(nErr).arg(QString::fromLatin1(audioErrorName(nErr)));
#endif

    *psShort = sReason;
    // failOpen() 会把 sReason 当作标题放在第一行，这里只追加正文，别重复一遍。
    *psDetail = details.join(QLatin1Char('\n'));
}

bool MainWindow::stopPlaybackAndWait()
{
    // P0-4：先作废排队任务，再请求停止/等待，避免“停止确认后旧任务又跑起来”。
    invalidateDecodeRun();
    // 宿主返回前必须确认 worker 已退出，否则不能 unmap 归档映射。
    if (m_videoWorker && !stopWorkerAndWait(2000))
    {
        qWarning() << "[Stop] 解码线程 2s 未退出，等待 doDecode 真正返回"
                      "（不能 QThread::wait：该线程长期运行事件循环）";
        if (!m_videoWorker->waitForDecodingStopped(30000))
        {
            qWarning() << "[Stop] doDecode 30s 仍未退出，拒绝释放上下文"
                          "（宿主据此不得 unmap）";
            m_bCleanupPending = true;
            return false;
        }
    }
    clearFFmpegResources(true);
    qDebug() << "[Stop] stopPlaybackAndWait";
    return true;
}

void MainWindow::stopPlayback()
{
    stopPlaybackAndWait();
}

bool MainWindow::isPlaybackStopped() const
{
    // 只读原子状态，不阻塞、不碰 FFmpeg 上下文；必须等 doDecode 真正退出才能
    // 让宿主 unmap/delete。m_videoWorker 由窗口析构管理，宿主查询期间窗口仍存活。
    return m_videoWorker == nullptr || !m_videoWorker->isDecodingActive();
}

void MainWindow::clearFFmpegResources(bool force)
{
    // P0-4：先作废排队中的旧任务，再停止线程；否则 stop 确认后旧任务仍可能
    // 读取即将释放的上下文。
    invalidateDecodeRun();
    // 停止视频解码线程
    const bool stopped = stopWorkerAndWait(2000);
    if (!stopped && !force)
    {
        // worker 仍在 doDecode 中，持有这些上下文的裸指针副本（VideoWorker::setContexts）；
        // 此刻释放会造成 use-after-free。挂起清理，等 decodingFinished（worker 已退出）再执行。
        m_bCleanupPending = true;
        if (timer->isActive()) timer->stop();
        if (audioOutput) audioOutput->stop();
        qWarning() << "[Stop] 解码线程未在 2s 内退出，推迟释放 FFmpeg 资源";
        return;
    }
    m_bCleanupPending = false;

    if (timer->isActive()) timer->stop();

    if (audioOutput) { delete audioOutput; audioOutput = nullptr; streamOut = nullptr; }

    if (swr_ctx)          { swr_free(&swr_ctx); swr_ctx = nullptr; }
    if (audio_out_buffer) { av_freep(&audio_out_buffer); audio_out_buffer = nullptr; }
    // 视频缩放上下文与 RGB 输出缓冲归解码线程所有：
    // 只有解码线程确实已经停止，才能安全地让它释放（否则会与正在进行的 sws_scale 竞争）。
    if (stopped && m_videoWorker)
        QMetaObject::invokeMethod(m_videoWorker, "releaseVideoResources", Qt::DirectConnection);
    av_channel_layout_uninit(&out_ch_layout);
    av_channel_layout_default(&out_ch_layout, AUDIO_OUT_CHANNELS);

    if (pFrame)      { av_frame_free(&pFrame);      pFrame      = nullptr; }
    if (pAudioFrame) { av_frame_free(&pAudioFrame); pAudioFrame = nullptr; }
    if (pCodecCtx)  { avcodec_free_context(&pCodecCtx);  pCodecCtx = nullptr; }
    if (aCodecCtx)  { avcodec_free_context(&aCodecCtx);  aCodecCtx = nullptr; }
    if (pFormatCtx) { avformat_close_input(&pFormatCtx); pFormatCtx = nullptr; }
    // avio_context_free 会释放 AVIOContext 当前使用的内部 buffer（m_avioInternalBuffer
    // 可能被 FFmpeg 替换过），因此这里只置空指针，不能单独再 free 一次。
    if (m_avioCtx)  { avio_context_free(&m_avioCtx); m_avioCtx = nullptr; }
    m_avioInternalBuffer = nullptr;
    // 数据源与 AVIO 内部缓冲已分离：完整文件数据需要单独释放
    if (m_avioBuffer) { av_freep(&m_avioBuffer); m_avioBuffer = nullptr; }
    m_memIO.data = nullptr;
    m_memIO.size = 0;
    m_memIO.pos  = 0;

    videoindex = -1;
    audioindex = -1;
    m_bPlaying = false;
    m_bPaused = false;
    m_bAudioOnly = false;  // 重置：下次播放时重新检测
    m_curVideoOutSize = QSize();   // 重置：下次播放时按新的画面区尺寸重算

    {
        QMutexLocker locker(m_audioMutex.get());
        byteBuf->clear();
    }
}

MainWindow::~MainWindow()
{
    if (timer->isActive()) timer->stop();

    // P0-5：m_videoThread 现在没有父对象（构造时 new QThread()），由这里显式管理。
    // 关键约束：**绝不能 delete 仍在运行的 QThread**（Qt 明确不支持，进程可能直接终止）。
    invalidateDecodeRun();
    bool safelyStopped = true;
    if (m_videoWorker)
    {
        // 析构也必须显式发出停止请求：invalidateDecodeRun() 只推进 runId/中断标志，
        // 不会唤醒阻塞在暂停条件变量上的解码循环，也不能打断帧调度里的等待。
        // 少了这一步时，暂停中析构会白等 3s 再落入“保留 worker”分支：
        // 线程/上下文泄漏，且 worker 仍持有窗口侧音频锁/缓冲的指针。
        // 等价于 stopWorkerAndWait() 的停止请求，但这里不再额外阻塞 2 秒。
        QMetaObject::invokeMethod(m_videoWorker, "requestStop", Qt::DirectConnection);
        safelyStopped = m_videoWorker->waitForDecodingStopped(3000);
    }

    if (!safelyStopped)
    {
        // worker 卡住且仍持有上下文的裸指针副本：释放上下文、delete worker、
        // delete QThread 三者都会 UAF / 导致进程终止。进程即将结束，全部保留
        // （脱离父子关系，避免 QObject 析构间接触发删除）。
        // 音频互斥锁/PCM 缓冲已改为 shared_ptr（worker 持有一份所有权），
        // 窗口析构后仍然有效，因此这条兜底路径不再留下悬空的 Qt 成员。
        qWarning() << "[Media] 解码线程未在 3s 内退出：保留 worker/线程/上下文，不删除";
        if (m_videoThread)
        {
            m_videoThread->setParent(nullptr);
            m_videoThread = nullptr;
        }
        m_videoWorker = nullptr;
        m_bCleanupPending = true;
        delete ui;
        return;
    }

    // force=true：析构后不再有后续播放，正常路径必须释放干净
    clearFFmpegResources(true);

    // 结束 QThread 事件循环；quit + wait 失败时同样不能 delete 线程。
    bool threadStopped = true;
    if (m_videoThread && m_videoThread->isRunning())
    {
        m_videoThread->quit();
        threadStopped = m_videoThread->wait(3000);
        if (!threadStopped)
        {
            qWarning() << "[Media] QThread 事件循环未退出：保留线程与 worker，不删除";
            m_videoThread->setParent(nullptr);
            m_videoThread = nullptr;
            m_videoWorker = nullptr;
            delete ui;
            return;
        }
    }

    // 线程已静止，worker 与线程都可显式回收。
    // （worker 无 parent；线程无 parent，必须在这里 delete，不能指望 QObject 析构。）
    if (m_videoWorker)
    {
        delete m_videoWorker;
        m_videoWorker = nullptr;
    }
    if (m_videoThread)
    {
        delete m_videoThread;
        m_videoThread = nullptr;
    }
    delete ui;
}

void MainWindow::updateProgressDisplay(void)
{
    // 显示格式 m:ss / m:ss (VLC 风格)
    int curMin = (int)m_nCurrentMs / 60000;
    int curSec = ((int)m_nCurrentMs % 60000) / 1000;
    int totalMin = (int)m_nDurationMs / 60000;
    int totalSec = ((int)m_nDurationMs % 60000) / 1000;

    QString timeText = QString("%1:%2 / %3:%4")
        .arg(curMin)
        .arg(curSec, 2, 10, QChar('0'))
        .arg(totalMin)
        .arg(totalSec, 2, 10, QChar('0'));

    if (timeText != ui->timeLabel->text())
        ui->timeLabel->setText(timeText);

    // 程序更新进度条（避免触发 seek 信号）
    if (!m_bUserDragging)
    {
        ui->progressSlider->blockSignals(true);
        ui->progressSlider->setValue((int)m_nCurrentMs);
        ui->progressSlider->blockSignals(false);
    }
}

// ====== 进度条拖动手柄 ======
void MainWindow::on_progressSlider_sliderPressed(void)
{
    m_bUserDragging = true;
    if (timer->isActive()) timer->stop();
}

void MainWindow::on_progressSlider_sliderMoved(int value)
{
    // 拖动时实时显示时间
    int min = value / 60000;
    int sec = (value % 60000) / 1000;
    int totalMin = (int)m_nDurationMs / 60000;
    int totalSec = ((int)m_nDurationMs % 60000) / 1000;

    QString timeText = QString("%1:%2 / %3:%4")
        .arg(min)
        .arg(sec, 2, 10, QChar('0'))
        .arg(totalMin)
        .arg(totalSec, 2, 10, QChar('0'));
    ui->timeLabel->setText(timeText);
}

void MainWindow::on_progressSlider_sliderReleased(void)
{
    m_bUserDragging = false;
    m_bSeekPending = true;
    m_nTargetMs = ui->progressSlider->value();
    qDebug() << "[Seek] sliderReleased, target=" << m_nTargetMs << "ms";

    // 重新启动定时器以执行 seek 并继续播放
    timer->start(20);
}

// ====== 播放/暂停 ======
// 注意：这里的 setPaused 必须用 Qt::DirectConnection，不能用 QueuedConnection。
// 原因：VideoWorker 位于 m_videoThread，而 doDecode() 是通过 QueuedConnection 进入的；
// doDecode() 是一个直到播放结束/停止才返回的长循环，整个播放期间都占着该线程的事件循环，
// 因此任何 QueuedConnection 的槽调用都会被排进队列却永远得不到执行 ——
// 表现为「暂停按钮点了没反应，视频照播」（音频因 audioOutput->suspend() 在主线程直接生效而看起来正常）。
// setPaused() 内部只做「原子标志写入 + 条件变量唤醒」且自身加锁，从主线程直接调用是线程安全的，
// 与本文件其余控制调用（requestStop / clearStopRequest / updateGenId / seek 里的 setPaused）保持一致。
void MainWindow::on_playPauseBtn_clicked(void)
{
    // Stop 或自然播放结束后 m_bPlaying=false：从起点重新播放（按钮此前是死控件）
    if (!m_bPlaying)
    {
        if (pFormatCtx == nullptr)
            return;   // 没有打开过媒体或资源已释放，无从重播
        if (timer->isActive()) timer->stop();
        doSeek(0);
        return;
    }

    m_bPaused = !m_bPaused;
    updatePlayPauseIcon();

    if (m_bPaused)
    {
        // 暂停：暂停 worker 帧调度 + 停止定时器 + 暂停音频
        QMetaObject::invokeMethod(m_videoWorker, "setPaused", Qt::DirectConnection, Q_ARG(bool, true));
        if (timer->isActive()) timer->stop();
        if (audioOutput) audioOutput->suspend();
        qDebug() << "[Play/Pause] Paused";
    }
    else
    {
        // 继续播放（同样必须 DirectConnection：暂停时 worker 正阻塞在条件变量上，
        // 事件循环依然被 doDecode 占着，队列投递无法唤醒它 → 会「暂停后无法恢复」）
        QMetaObject::invokeMethod(m_videoWorker, "setPaused", Qt::DirectConnection, Q_ARG(bool, false));
        if (!timer->isActive()) timer->start(20);
        ensureAudioStarted();   // 若曾被 Stop 过，此时音频流已失效，需要重新 start()
        qDebug() << "[Play/Pause] Playing";
    }
}

void MainWindow::updatePlayPauseIcon()
{
    // 三态：未播放/暂停显示 ▶，播放中显示 ⏸；Stop/EOF 后按钮应回到可重播状态
    if (!m_bPlaying || m_bPaused)
        ui->playPauseBtn->setText("▶");
    else
        ui->playPauseBtn->setText("⏸");
}

bool MainWindow::ensureAudioStarted()
{
    if (audioOutput == nullptr)
        return true;   // 无音频流（纯视频）

    if (audioOutput->state() == QAudio::StoppedState)
    {
        audioOutput->setVolume(m_nVolume / 100.0f);
        streamOut = audioOutput->start();
        return streamOut != nullptr;
    }
    if (audioOutput->state() == QAudio::SuspendedState)
    {
        audioOutput->resume();
        return true;
    }
    return streamOut != nullptr;
}

// ====== 停止 ======
void MainWindow::on_stopBtn_clicked(void)
{
    if (timer->isActive()) timer->stop();
    m_bPlaying = false;
    m_bPaused = false;
    updatePlayPauseIcon();

    // 清空视频画面（纯音频文件则显示提示文字）
    refreshVideoArea();

    // ====== 先停止 worker，再操作 FFmpeg 上下文，避免数据竞争导致崩溃 ======
    const bool workerStopped = stopWorkerAndWait(2000);
    if (!workerStopped)
        qWarning() << "[Stop] 解码线程未在 2s 内退出，跳过 FFmpeg 上下文重置";
    else
        m_ioInterrupt.store(0, std::memory_order_relaxed);   // 下面的 av_seek_frame 不能被中断

    // 重置进度（worker 已停止，此时操作上下文安全）
    if (workerStopped && pFormatCtx)
    {
        av_seek_frame(pFormatCtx, -1, 0, AVSEEK_FLAG_BACKWARD);
        if (pCodecCtx) avcodec_flush_buffers(pCodecCtx);
        if (aCodecCtx) avcodec_flush_buffers(aCodecCtx);
        QMutexLocker locker(m_audioMutex.get());
        byteBuf->clear();
    }

    m_nCurrentMs = 0;
    m_nSeekTargetMs = 0;
    m_nTargetMs = 0;
    m_bSeekPending = false;
    m_videoWorker->setSeekTarget(0);
    ui->progressSlider->blockSignals(true);
    ui->progressSlider->setValue(0);
    ui->progressSlider->blockSignals(false);
    ui->timeLabel->setText(QString("0:00 / %1:%2")
        .arg((int)m_nDurationMs / 60000)
        .arg(((int)m_nDurationMs % 60000) / 1000, 2, 10, QChar('0')));

    if (audioOutput) audioOutput->stop();

    // 只有 worker 真正停下来了才清除 stop 标志；超时仍放行会让旧线程
    // 在“已停止”的 UI 状态下继续解码，并与后续 seek/释放竞争。
    if (m_videoWorker && workerStopped)
    {
        QMetaObject::invokeMethod(m_videoWorker, "clearStopRequest", Qt::DirectConnection);
        QMetaObject::invokeMethod(m_videoWorker, "setPaused", Qt::DirectConnection, Q_ARG(bool, false));
    }
    else if (!workerStopped)
    {
        // 保留 stop 请求，等 worker 自己退出；不要清上下文/置 pending，
        // 否则同一文件之后无法重播。
        qWarning() << "[Stop] worker 未在 2s 内退出，保留上下文等待其退出";
    }

    qDebug() << "[Stop] Stopped";
}

// ====== 音量控制 ======
void MainWindow::on_volumeSlider_valueChanged(int value)
{
    m_nVolume = value;
    if (audioOutput)
    {
        audioOutput->setVolume(value / 100.0f);
    }
    qDebug() << "[Volume]" << value;
}

// ====== 执行 seek ======
void MainWindow::doSeek(qint64 ms)
{
    if (!pFormatCtx)
    {
        m_bPlaying = false;
        return;
    }
    // 纯音频文件：videoindex < 0，但 seek 仍然有效
    if (ms < 0) ms = 0;
    if (ms > m_nDurationMs) ms = m_nDurationMs;

    const qint64 previousMs = m_nCurrentMs;
    const bool   wasPlaying = m_bPlaying;

    m_bPlaying = false;
    m_bPaused = false;
    updatePlayPauseIcon();
    timer->stop();

    // 暂停视频解码线程（避免 seek 期间继续读帧）
    if (!stopWorkerAndWait(2000))
    {
        qWarning() << "[Seek] 解码线程未在 2s 内退出，放弃本次跳转";
        // P1-18 残留：stopWorkerAndWait() 会先把中断标志置 1，让阻塞中的读尽快返回。
        // worker 还没退出时必须复位，否则它下一次 av_read_frame 立即返回 AVERROR_EXIT，
        // 被 doDecodeRun 当成 EOF → 播放静默结束，本函数的“恢复播放”不可能生效。
        m_ioInterrupt.store(0, std::memory_order_relaxed);
        m_bSeekPending = false;
        m_nCurrentMs = previousMs;
        m_bPlaying = wasPlaying;   // 恢复 seek 前的播放状态，UI 不留在“已暂停”
        if (m_videoWorker)
        {
            // 停止标志只在 worker **确认已退出**（m_running==0）时才清：它仍在运行时
            // 清掉会让这次停止请求凭空消失，worker 继续按旧位置读包，后续 seek 的
            // 上下文归属也无法保证（P0-4 的教训）。未退出时保留停止请求，让它在下一次
            // 检查点自行退出，UI 由随后的 decodingFinished 收尾。
            if (m_videoWorker->waitForDecodingStopped(0))
            {
                QMetaObject::invokeMethod(m_videoWorker, "clearStopRequest", Qt::DirectConnection);
            }
            QMetaObject::invokeMethod(m_videoWorker, "setPaused", Qt::DirectConnection, Q_ARG(bool, false));
        }
        updatePlayPauseIcon();
        if (wasPlaying && timer) timer->start(20);
        return;
    }

    // 停止成功后解除中断标志：接下来的 av_seek_frame 不能被“停止”中断。
    m_ioInterrupt.store(0, std::memory_order_relaxed);

    // stream_index = -1 时，av_seek_frame 期望时间戳单位为 AV_TIME_BASE (微秒)；
    // UI 是相对时间轴，容器 PTS 起点非 0 时要补上起始偏移。
    int64_t target_ts_us = (ms + m_nStartMs) * 1000;
    qDebug() << "[Seek] doSeek to" << ms << "ms (ts=" << target_ts_us << "us)";

    // 优先回退到关键帧避免花屏；不支持的容器依次降级，尽量保证跳转可用
    int seek_ret = av_seek_frame(pFormatCtx, -1, target_ts_us, AVSEEK_FLAG_BACKWARD);
    if (seek_ret < 0)
        seek_ret = av_seek_frame(pFormatCtx, -1, target_ts_us, AVSEEK_FLAG_ANY);
    if (seek_ret < 0)
        seek_ret = avformat_seek_file(pFormatCtx, -1,
                                      std::numeric_limits<int64_t>::min(),
                                      target_ts_us,
                                      std::numeric_limits<int64_t>::max(), 0);

    // 重启解码线程（成功与失败两条路径共用）
    auto restartDecode = [this](int genId)
    {
        // 递增播放世代，使 seek 前的旧帧信号被 onFrameDecoded / onAudioPtsUpdated 过滤掉
        QMetaObject::invokeMethod(m_videoWorker, "updateGenId", Qt::DirectConnection, Q_ARG(int, genId));
        // P0-4：seek 也是一次新的播放世代（新的 runId），旧排队任务立即失效
        ++m_runId;
        QMetaObject::invokeMethod(m_videoWorker, "setContextRunId", Qt::DirectConnection,
                                  Q_ARG(quint64, m_runId));
        QMetaObject::invokeMethod(m_videoWorker, "clearStopRequest", Qt::DirectConnection);
        QMetaObject::invokeMethod(m_videoWorker, "setPaused", Qt::DirectConnection, Q_ARG(bool, false));
        queueDecode(m_runId);
        timer->start(20);
    };

    if (seek_ret < 0)
    {
        char errbuf[128];
        av_strerror(seek_ret, errbuf, sizeof(errbuf));
        qWarning() << "[Seek] Seek failed at" << ms << "ms:" << errbuf;

        // 不再假装成功。seek 失败时 IO 位置往往已被推到文件尾（FLV/TS 实测如此），
        // 先试着回到拖动前的位置，再不行就回到开头，避免恢复播放后立刻 EOF 结束。
        int64_t backTs = (previousMs + m_nStartMs) * 1000;
        if (av_seek_frame(pFormatCtx, -1, backTs, AVSEEK_FLAG_BACKWARD) < 0)
            av_seek_frame(pFormatCtx, -1, 0, AVSEEK_FLAG_BACKWARD);

        if (pCodecCtx) avcodec_flush_buffers(pCodecCtx);
        if (aCodecCtx) avcodec_flush_buffers(aCodecCtx);
        {
            QMutexLocker locker(m_audioMutex.get());
            byteBuf->clear();
        }

        m_nCurrentMs = previousMs;
        m_nSeekTargetMs = 0;
        // 清掉可能残留的快进标志，避免恢复播放后继续跳过输出
        m_videoWorker->setSeekTarget(0);
        m_bPlaying = wasPlaying;
        m_bPaused = false;
        updatePlayPauseIcon();
        ensureAudioStarted();   // Stop 过之后音频流已失效，不能只 resume()

        m_genCounter++;
        restartDecode(m_genCounter);
        statusBar()->showMessage(QStringLiteral("该媒体不支持拖动定位，已恢复原位播放"), 3000);
        return;
    }

    // 清理解码器内部缓冲，从关键帧开始重新解码
    if (pCodecCtx) avcodec_flush_buffers(pCodecCtx);
    if (aCodecCtx) avcodec_flush_buffers(aCodecCtx);

    // 清空音频缓存
    {
        QMutexLocker locker(m_audioMutex.get());
        byteBuf->clear();
    }

    m_nCurrentMs = ms;
    // 关键帧回退期间保护进度条，不让更早的帧 PTS 把位置拉回去
    m_nSeekTargetMs = ms;
    m_bPlaying = true;

    // 让解码线程进入快进：目标前的包照常解码但不显示，快速追上选中位置。
    // 直接调用即可：setSeekTarget 只做一次原子写，无需经元对象字符串调用
    // （qint64 的元类型名在 Qt5/Qt6 间并不一致，字符串调用可能静默失败）。
    qDebug() << "[Seek] fast-forward target(abs ms) =" << (ms + m_nStartMs);
    m_videoWorker->setSeekTarget(ms + m_nStartMs);

    updatePlayPauseIcon();
    ensureAudioStarted();   // 首次播放/Stop 后重播：StoppedState 需要重新 start()

    m_genCounter++;
    restartDecode(m_genCounter);
}

// 计算保持宽高比的目标输出尺寸（letterbox，竖条/横条留白由 Label 对齐控制）
QSize MainWindow::computeAspectRatioSize(int srcW, int srcH, int dstW, int dstH) const
{
    if (srcW <= 0 || srcH <= 0 || dstW <= 0 || dstH <= 0)
        return QSize(dstW, dstH);
    double ratio = (double)srcW / (double)srcH;
    double outRatio = (double)dstW / (double)dstH;

    int w = dstW, h = dstH;
    if (ratio > outRatio)
    {
        // 源更宽：以宽为准
        w = dstW;
        h = (int)(dstW / ratio + 0.5);
        if (h > dstH) { h = dstH; w = (int)(dstH * ratio + 0.5); }
    }
    else
    {
        // 源更高或相等：以高为准
        h = dstH;
        w = (int)(dstH * ratio + 0.5);
        if (w > dstW) { w = dstW; h = (int)(dstW / ratio + 0.5); }
    }
    return QSize(w, h);
}

// 大文件路径通道入口：设置一个待打开路径，再复用 showVideo 的通用流程（P1-2）
int MainWindow::showVideoFile(const QString &sPath)
{
    m_sPendingPath = sPath;
    return showVideo(nullptr, 0);
}

// v4：宿主内存映射入口。直接复用 showVideo 的通用流程，仅标记数据来自外部映射，
// 播放期间宿主必须保持映射有效（换文件/stopPlayback 后由宿主释放）。
int MainWindow::showVideoMapped(char *szFileData, qint64 nFileLen)
{
    if (szFileData == nullptr || nFileLen <= 0)
        return -1;
    m_bMappedInput = true;
    const int nRet = showVideo(szFileData, nFileLen);
    m_bMappedInput = false;
    return nRet;
}

int MainWindow::showVideo(char *szFileData, qint64 nFileLen)
{
    const QString byPath = m_sPendingPath;
    m_sPendingPath.clear();
    if (byPath.isEmpty() && (szFileData == nullptr || nFileLen <= 0))
        return -1;

    // v6：新的打开尝试开始，先丢掉上一次的失败原因，避免宿主读到陈旧说明
    clearLastError();

    if (timer->isActive()) timer->stop();

    // 提前递增播放世代：本次打开之前排队在 UI 线程事件队列里的旧帧信号
    // （上一文件的 frameDecoded）必须被 onFrameDecoded 的世代校验拦掉，
    // 否则它们会在新文件解码出第一帧之前把旧画面重新画上去。
    ++m_genCounter;

    // 清理上次播放的资源（包含停止视频解码线程）
    clearFFmpegResources();
    if (m_bCleanupPending)
    {
        // 上一次的解码线程尚未退出，FFmpeg 上下文仍被 worker 引用；
        // 此刻不能覆盖指针，否则既泄漏又可能 UAF。等 decodingFinished 补做清理。
        // 失败同样要有原因（v6）：这属于"稍后再试"，不是"文件有问题"。
        m_sLastError = tr("上一个文件的解码线程尚未退出，暂时无法打开新文件");
        m_sFailureDetail = m_sLastError + QLatin1Char('\n')
                + tr("请稍等一两秒后重新打开该文件。");
        qWarning() << "[ShowVideo]" << m_sLastError;
        return -1;
    }

    // 立即清空画面区：切换文件时上一文件的最后一帧必须消失。
    // 若新文件没有视频流（如 WAV），之后永远不会有视频帧到来覆盖它，
    // 残留的旧画面就会一直停留（表现为「播放 WAV 时画面还是上一个 MP4」）。
    clearVideoPicture();

    av_channel_layout_default(&out_ch_layout, AUDIO_OUT_CHANNELS);

    pFormatCtx = avformat_alloc_context();
    if (!pFormatCtx)
        return failOpen(tr("内存不足，无法创建媒体解析上下文"));
    // P1-18：给打开/探测阶段装上中断回调。stop/换文件时 m_ioInterrupt 置 1，
    // 阻塞中的 avformat_open_input / find_stream_info 会尽快返回而不是一直卡住。
    pFormatCtx->interrupt_callback.callback = fwIoInterruptCallback;
    pFormatCtx->interrupt_callback.opaque = &m_ioInterrupt;
    m_ioInterrupt.store(0, std::memory_order_relaxed);

    if (byPath.isEmpty())
    {
        // —— 内存播放：整个文件由主程序读入后交给插件 ——
        if (m_bMappedInput)
        {
            // v4 内存映射通道：宿主已把归档内容区映射为只读内存，直接作为
            // AVIO 数据源，不再 av_malloc + memcpy 复制一整份（大视频的关键）。
            m_memIO.data = reinterpret_cast<unsigned char *>(szFileData);
            m_memIO.size = nFileLen;
            m_memIO.pos  = 0;
        }
        else
        {
            // 将传入的数据拷贝为独立的内存数据源
            m_avioBuffer = (unsigned char *)av_malloc(nFileLen);
            if (!m_avioBuffer)
                return failOpen(tr("内存不足，无法分配媒体读取缓冲（%1 字节）").arg(nFileLen));
            memcpy(m_avioBuffer, szFileData, nFileLen);
            m_memIO.data = m_avioBuffer;
            m_memIO.size = nFileLen;
            m_memIO.pos  = 0;
        }

        // AVIOContext 的内部读缓冲与数据源分离，并挂上 read / seek 回调。
        // 有了 seek 回调，pb->seekable = AVIO_SEEKABLE_NORMAL 且 avio_size() 可用，
        // av_seek_frame 与容器时长估算才能对所有格式正常工作。
        const int avioBufSize = 64 * 1024;
        m_avioInternalBuffer = (unsigned char *)av_malloc(avioBufSize);
        if (!m_avioInternalBuffer)
            return failOpen(tr("内存不足，无法分配媒体读取缓冲区"));
        m_avioCtx = avio_alloc_context(m_avioInternalBuffer, avioBufSize, 0,
                                       &m_memIO, &memIORead, nullptr, &memIOSeek);
        if (!m_avioCtx)
        {
            // 创建失败时 AVIOContext 尚未接管 buffer，需要自行释放
            av_freep(&m_avioInternalBuffer);
            return failOpen(tr("无法创建媒体读取上下文（内存不足）"));
        }
        m_avioCtx->seekable = AVIO_SEEKABLE_NORMAL;
        pFormatCtx->pb = m_avioCtx;
        // 标记自定义 IO：avformat_close_input 将不负责释放 pb，
        // 由我们手动 avio_context_free 释放，避免双重释放导致崩溃。
        pFormatCtx->flags |= AVFMT_FLAG_CUSTOM_IO;
        const int nOpenRet = avformat_open_input(&pFormatCtx, nullptr, nullptr, nullptr);
        if (nOpenRet < 0)
            return failOpen(tr("无法识别该文件的媒体格式：%1").arg(avErrText(nOpenRet)),
                            tr("文件可能已损坏、被截断，或使用了当前不支持的封装格式。"));
    }
    else
    {
        // —— 大文件路径通道：FFmpeg 直接按文件流式读取，无需把数 GB 内容读入内存 ——
        const QByteArray pathUtf8 = byPath.toUtf8();
        const int nOpenRet = avformat_open_input(&pFormatCtx, pathUtf8.constData(), nullptr, nullptr);
        if (nOpenRet < 0)
            return failOpen(tr("无法打开媒体文件 %1：%2").arg(QFileInfo(byPath).fileName(), avErrText(nOpenRet)),
                            tr("文件可能已损坏、被截断，或使用了当前不支持的封装格式。"));
    }

    const int nInfoRet = avformat_find_stream_info(pFormatCtx, nullptr);
    if (nInfoRet < 0)
        return failOpen(tr("无法读取媒体流信息：%1").arg(avErrText(nInfoRet)),
                        tr("文件头之后的内容无法解析，文件可能已损坏或被截断。没找到可播放的音频/视频流。\n"
                           "这次解析了 %1 个流，但没有任何一个能确定参数。")
                            .arg(pFormatCtx ? pFormatCtx->nb_streams : 0));

    // 用 av_find_best_stream 选择默认/最佳视频与音频流（比首个匹配更稳健）
    AVStream *vstream = nullptr, *astream = nullptr;
    videoindex = av_find_best_stream(pFormatCtx, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    audioindex = av_find_best_stream(pFormatCtx, AVMEDIA_TYPE_AUDIO, -1, videoindex, nullptr, 0);
    if (videoindex >= 0)
        vstream = pFormatCtx->streams[videoindex];
    if (audioindex >= 0)
        astream  = pFormatCtx->streams[audioindex];

    // 视频与音频至少要有一种流才能播放（支持纯视频 / 纯音频 / 音视频都有）
    if (videoindex < 0 && audioindex < 0)
        return failOpen(tr("文件里没有可播放的音频或视频流"),
                        tr("解析成功，但只找到字幕/封面/数据流。这个查看器只播放音频与视频。"));
    m_bAudioOnly = (videoindex < 0);

    // 流信息确定后再次刷新画面区：纯音频文件没有视频流，画面区应显示提示文字，
    // 而不是空白（更不能残留上一个视频文件的最后一帧）。
    refreshVideoArea();

    // 音频输出设置（仅在有音频流时创建，无声视频不需要）
    if (audioindex >= 0)
    {
        QAudioFormat fmt;
        fmt.setSampleRate(AUDIO_OUT_SAMPLE_RATE);
        fmt.setChannelCount(AUDIO_OUT_CHANNELS);
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
        // Qt6：QAudioSink 取代 Qt5 的 QAudioOutput，采样格式改用 setSampleFormat
        fmt.setSampleFormat(QAudioFormat::Int16);
#else
        fmt.setSampleSize(16);
        fmt.setCodec("audio/pcm");
        fmt.setByteOrder(QAudioFormat::LittleEndian);
        fmt.setSampleType(QAudioFormat::SignedInt);
#endif
        // P1-20：设备启动失败必须可见且**说明真实原因**。纯音频文件没有声音
        // 就等于「打不开」，不能显示成正在播放；带视频文件可以无声降级，
        // 但要在状态栏说清楚是"这台机器没有输出设备"还是"文件有问题"。
        QString sAudioWhy, sAudioDetail;
        if (!startAudioOutput(fmt, astream, &sAudioWhy, &sAudioDetail))
        {
            if (videoindex < 0)
                return failOpen(sAudioWhy, sAudioDetail);
            qWarning() << "[ShowVideo] 音频输出不可用，降级为无声播放:" << sAudioWhy;
            statusBar()->showMessage(tr("音频输出不可用：%1 —— 将以无声方式播放。").arg(sAudioWhy), 12000);
        }
    }

    // ========== 视频解码（仅当存在视频流时）==========
    if (videoindex >= 0)
    {
        pCodecCtx = avcodec_alloc_context3(nullptr);
        if (!pCodecCtx || avcodec_parameters_to_context(pCodecCtx, vstream->codecpar) < 0)
            return failOpen(tr("视频解码器初始化失败（内存不足或流参数异常，codec_id=%1）")
                                .arg(vstream->codecpar ? vstream->codecpar->codec_id : 0));

        // 解码包的时间基必须与所属流一致。libavcodec 用 pkt_timebase 把
        // skip_samples / discard_padding（MP3 LAME/Xing、AAC priming、Opus pre-skip
        // 等 gapless 信息）换算成时间戳来修正 frame->pts / duration。
        // 未设置时 pkt_timebase.num == 0，FFmpeg 只能打印
        // "Could not update timestamps for skipped/discarded samples" 并放弃修正，
        // 导致音频帧 PTS 偏早约一个 encoder delay（mp3 约 25ms）。
        pCodecCtx->pkt_timebase = vstream->time_base;

        // 启用多线程解码（大文件/高分辨率下显著提升流畅度）
        // threads=0 让 FFmpeg 根据 CPU 核心数自动选择线程数
        // 同时允许帧级和分片级线程，由解码器自行选择其支持的模式
        pCodecCtx->thread_count = 0;
        pCodecCtx->thread_type = FF_THREAD_FRAME | FF_THREAD_SLICE;

        const AVCodec *videoCodec = avcodec_find_decoder(pCodecCtx->codec_id);
        if (!videoCodec)
            return failOpen(tr("找不到可用的视频解码器：%1").arg(QString::fromUtf8(avcodec_get_name(pCodecCtx->codec_id))),
                            tr("当前插件自带的 FFmpeg 不含该编码的解码器。"));
        const int nVCodecRet = avcodec_open2(pCodecCtx, videoCodec, nullptr);
        if (nVCodecRet < 0)
            return failOpen(tr("视频解码器无法打开：%1").arg(avErrText(nVCodecRet)),
                            tr("解码器：%1").arg(QString::fromUtf8(videoCodec->long_name ? videoCodec->long_name
                                                                                       : videoCodec->name)));
    }

    // ========== 音频解码（仅当存在音频流时）==========
    if (audioindex >= 0 && astream)
    {
        aCodecCtx = avcodec_alloc_context3(nullptr);
        if (!aCodecCtx || avcodec_parameters_to_context(aCodecCtx, astream->codecpar) < 0)
            return failOpen(tr("音频解码器初始化失败（内存不足或流参数异常，codec_id=%1）")
                                .arg(astream->codecpar ? astream->codecpar->codec_id : 0));

        // 同视频解码器：不设置 pkt_timebase 会让 gapless 跳过样本无法修正 PTS
        aCodecCtx->pkt_timebase = astream->time_base;

        const AVCodec *audioCodec = avcodec_find_decoder(aCodecCtx->codec_id);
        if (!audioCodec)
            return failOpen(tr("找不到可用的音频解码器：%1").arg(QString::fromUtf8(avcodec_get_name(aCodecCtx->codec_id))),
                            tr("当前插件自带的 FFmpeg 不含该编码的解码器。"));
        const int nACodecRet = avcodec_open2(aCodecCtx, audioCodec, nullptr);
        if (nACodecRet < 0)
            return failOpen(tr("音频解码器无法打开：%1").arg(avErrText(nACodecRet)),
                            tr("解码器：%1").arg(QString::fromUtf8(audioCodec->long_name ? audioCodec->long_name
                                                                                         : audioCodec->name)));
    }

    byteBuf->clear();

    // 创建帧（视频帧仅在有视频流时分配）
    if (videoindex >= 0)
    {
        pFrame = av_frame_alloc();
        if (!pFrame)
            return failOpen(tr("内存不足，无法分配视频解码帧"));
    }
    pAudioFrame = av_frame_alloc();
    if (!pAudioFrame)
        return failOpen(tr("内存不足，无法分配音频解码帧"));

    // 音频重采样设置（仅在有音频流时）
    out_sample_rate = AUDIO_OUT_SAMPLE_RATE;
    int audio_out_samples_max = 0;  // 传递给 worker 作为音频缓冲容量上限；无声视频时为 0

    if (audioindex >= 0 && aCodecCtx)
    {
        // 1. 先创建并初始化重采样上下文（参照 resample_audio.c）
        swr_ctx = nullptr;
        int swr_ret = swr_alloc_set_opts2(&swr_ctx, &out_ch_layout, AUDIO_OUT_FORMAT, out_sample_rate,
                                          &aCodecCtx->ch_layout, aCodecCtx->sample_fmt,
                                          aCodecCtx->sample_rate, 0, nullptr);
        if (swr_ret < 0 || !swr_ctx)
        {
            QString swrErr;
            if (swr_ret < 0)
            { char errbuf[128]; av_strerror(swr_ret, errbuf, sizeof(errbuf)); swrErr = QString::fromUtf8(errbuf); }
            else
                swrErr = QStringLiteral("swr_ctx null");
            qWarning() << "[ShowVideo] 音频重采样上下文创建失败:" << swrErr;
        }
        else if (swr_init(swr_ctx) < 0)
        {
            qWarning() << "[ShowVideo] 音频重采样初始化失败.";
            swr_free(&swr_ctx);
            swr_ctx = nullptr;
        }

        // 2. 计算重采样输出缓冲大小
        //    使用 swr_get_out_samples() 获取含内部滤波器延迟的实际所需缓冲区大小，
        //    避免 swr_convert 写入超出缓冲区（特别是采样率不同时的重采样场景）。
        int in_samples = aCodecCtx->frame_size;
        if (in_samples <= 0) in_samples = aCodecCtx->sample_rate;
        if (swr_ctx)
        {
            audio_out_samples_max = swr_get_out_samples(swr_ctx, in_samples);
            if (audio_out_samples_max <= 0)
            {
                // swr_get_out_samples 返回非正值时，回退到按比例估算
                audio_out_samples_max = (int)av_rescale_rnd(
                    in_samples, out_sample_rate, aCodecCtx->sample_rate, AV_ROUND_UP);
            }
        }
        else
        {
            // swr_ctx 不可用时，按比例估算
            audio_out_samples_max = (int)av_rescale_rnd(
                in_samples, out_sample_rate, aCodecCtx->sample_rate, AV_ROUND_UP);
        }
        // 额外预留 64 个样本空间以应对边界情况
        audio_out_samples_max += 64;

        audio_out_buffer = (uint8_t *)av_malloc(
            av_samples_get_buffer_size(nullptr, AUDIO_OUT_CHANNELS, audio_out_samples_max, AUDIO_OUT_FORMAT, 1));
        if (!audio_out_buffer)
            return failOpen(tr("内存不足，无法分配音频输出缓冲"));
    }

    // === 计算视频输出尺寸（保持宽高比，仅视频文件） ===
    // 注意：sws 上下文由解码线程自己创建 —— 窗口缩放时必须在解码线程内重建，
    // 主线程不能释放正在被 sws_scale 使用的缓冲。这里只算出目标尺寸。
    int outW = 0, outH = 0;
    if (videoindex >= 0)
    {
        int dstW = ui->videoLabel->size().width();
        int dstH = ui->videoLabel->size().height();
        if (dstW <= 0) dstW = 640;
        if (dstH <= 0) dstH = 480;
        QSize outSize = computeAspectRatioSize(pCodecCtx->width, pCodecCtx->height, dstW, dstH);
        outW = outSize.width();
        outH = outSize.height();
    }

    // 总时长(毫秒)：容器 -> 流 -> 按比特率/文件大小估算 -> 兜底
    // 与失败页共用 probeDurationMs()，避免两处算法漂移。
    m_nDurationMs = probeDurationMs(pFormatCtx, vstream, astream);
    if (m_nDurationMs <= 0) m_nDurationMs = 60000;
    qDebug() << "[ShowVideo] 总时长(ms) = " << m_nDurationMs;

    // 部分容器（MPEG-TS / MP3）的 PTS 起点非 0：进度显示要减去该偏移，
    // seek 目标要加上该偏移，才能与 UI 的相对时间轴对齐。
    m_nStartMs = 0;
    if (pFormatCtx->start_time != AV_NOPTS_VALUE && pFormatCtx->start_time > 0)
        m_nStartMs = pFormatCtx->start_time / 1000;
    qDebug() << "[ShowVideo] 起始偏移(ms) = " << m_nStartMs;

    m_nCurrentMs = 0;
    m_nSeekTargetMs = 0;

    // 进度条范围
    ui->progressSlider->setRange(0, (int)m_nDurationMs);
    ui->progressSlider->setEnabled(true);
    ui->progressSlider->setValue(0);

    // 时间显示
    int totalMin = (int)m_nDurationMs / 60000;
    int totalSec = ((int)m_nDurationMs % 60000) / 1000;
    ui->timeLabel->setText(QString("0:00 / %1:%2").arg(totalMin).arg(totalSec, 2, 10, QChar('0')));

    m_bUserDragging = false;
    m_bSeekPending = false;
    m_nTargetMs = 0;
    m_bPaused = false;

    // 开始播放（先置 m_bPlaying，再刷新图标：图标三态依赖它）
    m_bPlaying = true;
    updatePlayPauseIcon();

    // 播放世代已在函数开头递增过（用于让上一文件排队中的帧信号失效），
    // 此处直接把当前世代交给 worker，使新帧的 genId 与 m_genCounter 一致。
    // P0-4：同时分配新的 runId —— 上下文、排队任务、停止等待都绑定到它。
    ++m_runId;
    m_ioInterrupt.store(0, std::memory_order_relaxed);
    m_videoWorker->setContexts(pFormatCtx,
                               pCodecCtx, videoindex,
                               aCodecCtx, audioindex,
                               (videoindex >= 0) ? pCodecCtx->width  : 0,
                               (videoindex >= 0) ? pCodecCtx->height : 0,
                               (videoindex >= 0) ? pCodecCtx->pix_fmt : AV_PIX_FMT_NONE,
                               pFrame, pAudioFrame,
                               swr_ctx, audio_out_buffer,
                               m_audioMutex, byteBuf, out_sample_rate,
                               m_genCounter,
                               audio_out_samples_max,
                               m_runId);

    // 请求解码线程按目标尺寸输出（setContexts 已清空旧请求，必须在其之后调用）。
    // 之后窗口缩放时由 updateVideoOutputSize() 再次请求新尺寸。
    if (videoindex >= 0)
    {
        m_curVideoOutSize = QSize(outW, outH);
        m_videoWorker->requestOutputSize(outW, outH);
    }

    // 启动视频解码线程（异步）。queueDecode 会把当前 runId 交给任务，
    // 过期任务在入口即被 worker 丢弃。
    queueDecode(m_runId);

    // 启动定时器（用于音频播放 + UI 更新）
    timer->start(20);

    return 0;
}
