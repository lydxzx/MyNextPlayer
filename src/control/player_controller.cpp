#include "player_controller.h"
#include "subtitle/osd_manager.h"
#include "core/config/config.h"
#include "audio/AudioOutput.h"
#include "audio/audio_device_resolve.h"
#include "pipeline/seek_coordinator.h"   // 【seek 时序台账】seektrace
#include "pipeline/metrics_state.h"      // 只读诊断指标单一实现（IPC/嵌入共用）
#include "control/diag_report.h"          // 脱敏诊断报告组装/落盘（单一实现）
#include "control/playlist_state.h"       // "url|title" 拆分（播放列表命令）
#include "util/log.h"
#include <iostream>
#include <sstream>
#include <iomanip>
#include <cmath>

namespace jishi { namespace control {

PlayerController::PlayerController(jishi::pipeline::IPipeline* pipeline, jishi::subtitle::OsdManager* osd_manager)
    : pipeline_(pipeline), osd_manager_(osd_manager) {
    // 键位绑定：input.conf（未配置→全默认键位）
    bindings_.load("");
    // OSD 时长配置项（0=沿用调用方时长）
    auto& cfg = jishi::config::ConfigManager::getInstance();
    if (cfg.isLoaded()) {
        osd_duration_ms_ = cfg.getInt(CONFIG_KEY_OSD_DURATION, 0);
    }
}

PlayerController::~PlayerController() {
}

// 辅助函数：格式化时间（秒 -> HH:MM:SS）
static std::string formatTime(double seconds) {
    int total_seconds = static_cast<int>(seconds);
    int hours = total_seconds / 3600;
    int minutes = (total_seconds % 3600) / 60;
    int secs = total_seconds % 60;
    
    std::ostringstream oss;
    if (hours > 0) {
        oss << std::setfill('0') << std::setw(2) << hours << ":";
    }
    oss << std::setfill('0') << std::setw(2) << minutes << ":"
        << std::setfill('0') << std::setw(2) << secs;
    return oss.str();
}

// 辅助函数：clamp - 限制值在范围内
static double clamp(double value, double min_val, double max_val) {
    if (value < min_val) return min_val;
    if (value > max_val) return max_val;
    return value;
}

// 辅助函数：显示 OSD（简化版，只负责调用）
void PlayerController::showOsd(const std::string& text, int duration_ms, int position) {
    if (!osd_manager_ || !pipeline_) {
        return;
    }

    // 配置 osd_duration（ms）覆盖调用方时长（0=沿用）
    if (osd_duration_ms_ > 0) {
        duration_ms = osd_duration_ms_;
    }

    // 使用音频时钟作为 OSD 的 Start 时间
    double current_time = pipeline_->getAudioClock();
    osd_manager_->show_osd(text, current_time, duration_ms, position);
}

// ===================================================================
// 自定义键位动作分发（input.conf）
// 语义与下方默认键位一致；返回 false 表示该动作无法执行（回退默认）
// ===================================================================
bool PlayerController::executeAction(KeyAction action) {
    if (!pipeline_) {
        return false;
    }

    switch (action) {
        case KeyAction::QUIT:
            should_quit_ = true;
            return true;

        case KeyAction::PLAY_PAUSE:
            if (getState() == PlaybackState::PLAYING) pause();
            else if (getState() == PlaybackState::PAUSED) play();
            return true;

        case KeyAction::SEEK_BACK:
        case KeyAction::SEEK_FWD:
            // 改走 seekBy：按 getCurrentTime()±N 计算会被关键帧
            // 落点的时钟重锚打断（落点 K 早于目标 ⇒ 下一次又从 K 起算，长按
            // 连发原地打转，实测目标序列 7.2→5.0→5.1→5.0…）。seekBy 以
            // "上次请求目标"（seek_intent_time_，不随落点回写）为基准累积。
            seekByKey(action == KeyAction::SEEK_BACK ? -SEEK_STEP : SEEK_STEP);
            return true;

        case KeyAction::VOLUME_UP:
            setVolume((getVolume() + 5 > 150) ? 150 : getVolume() + 5);
            return true;

        case KeyAction::VOLUME_DOWN:
            setVolume((getVolume() - 5 < 0) ? 0 : getVolume() - 5);
            return true;

        case KeyAction::MUTE:
            if (isMuted()) unmute(); else mute();
            return true;

        case KeyAction::AUDIO_DEVICE:   // 循环切换音频输出设备
            cycleAudioDevice();
            return true;

        case KeyAction::SUB_TOGGLE:
            toggleSubtitle();
            return true;

        case KeyAction::SUB_TRACK:
            nextSubtitleTrack();
            return true;

        case KeyAction::AUDIO_TRACK:
            pipeline_->switchAudioTrack();
            return true;

        case KeyAction::FULLSCREEN:
            pipeline_->toggleFullscreen();
            return true;

        case KeyAction::VIEW_MODE:
            pipeline_->cycleViewMode();
            return true;

        case KeyAction::SCREENSHOT:
            pipeline_->requestScreenshot();
            return true;

        case KeyAction::SPEED_DOWN: {
            double sp = pipeline_->getSpeed();
            pipeline_->setSpeed((sp > 1.0) ? 1.0 : (sp > 0.5 ? 0.5 : 0.25));
            return true;
        }

        case KeyAction::SPEED_UP: {
            double sp = pipeline_->getSpeed();
            pipeline_->setSpeed((sp < 1.0) ? 1.0 : (sp < 2.0 ? 2.0 : 4.0));
            return true;
        }

        case KeyAction::FRAME_STEP:
            pipeline_->frameStep();
            return true;

        case KeyAction::AB_LOOP:
            pipeline_->toggleAbLoop();
            return true;

        case KeyAction::ITEM_NEXT:
            return requestMediaNav(1);

        case KeyAction::ITEM_PREV:
            return requestMediaNav(-1);

        case KeyAction::AUDIO_DELAY_UP:
            pipeline_->adjustAudioDelay(0.1);
            return true;

        case KeyAction::AUDIO_DELAY_DOWN:
            pipeline_->adjustAudioDelay(-0.1);
            return true;

        case KeyAction::DIAG_EXPORT:
            return exportDiagnosticReport();

        default:
            return false;
    }
}

bool PlayerController::requestMediaNav(int delta) {
    if (delta == 0) {
        return false;
    }
    if (!media_nav_) {
        MNP_LOGW_STREAM_ERR("Media", "media.nav state=ignored reason=no_handler");
        return false;
    }
    showOsd(delta > 0 ? "下一曲" : "上一曲", 1000, 1);
    MNP_LOGI_STREAM_OUT("Media", "media.nav request=" << (delta > 0 ? "next" : "prev"));
    media_nav_(delta);
    return true;
}

void PlayerController::play() {
    if (!pipeline_) return;
    
    // seek 在途时不丢弃播放请求：resumePlayback 会把它记成 pending，
    // 由渲染循环在 executeSeek 收口后补执行（原先直接 return 会让"暂停态
    // 连发 seek 后立刻播放"永远停在暂停）。

    // 【片尾重播】暂停在片尾时按播放 = 从头重播（mpv keep-open /
    // VLC / YouTube Replay 同行为）。否则 resume 没有新帧可播，按钮像没反应。
    if (getState() == PlaybackState::PAUSED) {
        const double dur = pipeline_->getDuration();
        const double pos = pipeline_->getCurrentTime();
        constexpr double kEndWindow = 0.3;
        if (dur > 1.0 && pos >= dur - kEndWindow) {
            pipeline_->seek(0.0);
            pipeline_->resumePlayback();
            setState(PlaybackState::PLAYING);
            showOsd("▶ 从头播放 | " + formatTime(dur), 1000, 1);
            MNP_LOGI_STREAM_OUT("Pipeline", "playback.eof_restart action=seek_0s");
            return;
        }
    }

    if (getState() == PlaybackState::PAUSED) {
        pipeline_->resumePlayback();
        setState(PlaybackState::PLAYING);
        // 显示播放 OSD，包含时间信息，左下角
        double current_time = pipeline_->getCurrentTime();
        double duration = pipeline_->getDuration();
        std::string current_str = formatTime(current_time);
        std::string total_str = formatTime(duration);
        showOsd("▶ " + current_str + " | " + total_str, 1000, 1);
    } else if (getState() == PlaybackState::STOPPED) {
        setState(PlaybackState::PLAYING);
        // 显示播放 OSD，包含时间信息，左下角
        double current_time = pipeline_->getCurrentTime();
        double duration = pipeline_->getDuration();
        std::string current_str = formatTime(current_time);
        std::string total_str = formatTime(duration);
        showOsd("▶ " + current_str + " | " + total_str, 1000, 1);
    }
}

void PlayerController::pause() {
    if (!pipeline_) return;
    
    // 如果正在 SEEK，忽略暂停请求
    if (pipeline_->isSeeking()) {
        return;
    }
    
    if (getState() == PlaybackState::PLAYING) {
        pipeline_->pausePlayback();
        setState(PlaybackState::PAUSED);
        // 显示暂停 OSD，包含时间信息，左下角
        double current_time = pipeline_->getCurrentTime();
        double duration = pipeline_->getDuration();
        std::string current_str = formatTime(current_time);
        std::string total_str = formatTime(duration);
        showOsd("⏸ " + current_str + " | " + total_str, 1000, 1);
    }
}

void PlayerController::stop() {
    // 空管线：无可停之会话，幂等无操作（void 无错误通道；口径与 play()/pause()/
    // seek() 的空守卫一致，不动 state_ 镜像）。生产路径管线恒非空，此守卫为防御收口。
    if (!pipeline_) return;
    if (getState() != PlaybackState::STOPPED) {
        pipeline_->stopPlayback();
        setState(PlaybackState::STOPPED);
    }
}

void PlayerController::seek(double timestamp) {
    if (!pipeline_) return;

    // 【缺陷修复】旧实现 isSeeking() 时丢弃新请求 + 渲染线程同步执行 seek
    //（与 demuxLoop 的 av_read_frame 并发）→ 连续快速敲击左右键崩溃。
    // 现 pipeline::seek() 仅投递请求（demuxLoop 单线程消费，连击合并覆盖
    // target），此处不再丢弃。
    double duration = pipeline_->getDuration();

    // 执行 SEEK（Pipeline::seek() 内部会再次 clamp，确保安全）
    pipeline_->seek(timestamp);

    // 显示 SEEK OSD 的目标与实际投递钳制口径一致（避免片尾显示 110.0/100.0）
    double shown = timestamp;
    if (!std::isfinite(shown)) shown = 0.0;
    if (duration > 0.0) {
        const double upper = (duration > 0.1) ? (duration - 0.1) : 0.0;
        if (shown < 0.0) shown = 0.0;
        if (shown > upper) shown = upper;
    } else if (shown < 0.0) {
        shown = 0.0;
    }
    std::string target_str = formatTime(shown);
    std::string total_str = formatTime(duration);
    showOsd(" " + target_str + " | " + total_str, 1000, 0);
}

void PlayerController::seekByKey(double delta) {
    if (!pipeline_) return;

    // 相对 seek 走 seekBy：基准 = max(显示位置, 上次请求目标)，
    // 关键帧落点重锚不再打断连发累积；OSD 显示本次请求目标（返回值）。
    const double target = pipeline_->seekBy(delta);
    showOsd(" " + formatTime(target) + " | " +
                formatTime(pipeline_->getDuration()), 1000, 0);
}

void PlayerController::setVolume(int volume) {
    // 限制范围 0-150（>100% 为软件增益 boost，软限幅防削波破音）
    if (volume < 0) volume = 0;
    if (volume > 150) volume = 150;
    
    // 镜像值归控制器自有：空管线下仍更新（queryState/getVolume/isMuted 读它）。
    // 本类无 replacePipeline 入口，空管线不会再变非空，故不做待下发缓存。
    volume_.store(volume, std::memory_order_release);
    muted_.store(false, std::memory_order_release);

    // 通知 Pipeline 更新音量（空管线静默跳过；OSD 由 showOsd 自带空守卫）
    if (pipeline_) {
        pipeline_->setVolume(volume);
    }

    // 显示 OSD
    showOsd("音量: " + std::to_string(volume) + "%", 1000, 0);
}

void PlayerController::restoreVolume(int volume) {
    if (volume < 0) volume = 0;
    if (volume > 150) volume = 150;
    volume_.store(volume, std::memory_order_release);
    muted_.store(false, std::memory_order_release);
    if (pipeline_) {
        pipeline_->setVolume(volume);
    }
}

// 循环切换音频输出设备
// 候选序列 = [默认(空串)] + SDL 枚举到的输出设备；播放中可热切换。
// 设备列表为空（如无声卡的 CI/WSL 环境）时给出明确提示，不做无意义的切换。
void PlayerController::cycleAudioDevice() {
    if (!pipeline_) return;

    const std::vector<std::string> devices = pipeline_->listAudioDevices();
    if (devices.empty()) {
        showOsd("无可切换的音频设备", 1500, 0);
        MNP_LOGW_ERR("Audio", "device.none_available action=cycle_rejected");
        return;
    }

    // 候选项：默认 + 各设备
    std::vector<std::string> candidates;
    candidates.emplace_back("");  // 默认设备
    for (const auto& d : devices) candidates.push_back(d);

    const std::string cur = pipeline_->currentAudioDevice();
    size_t idx = 0;
    for (size_t i = 0; i < candidates.size(); ++i) {
        if (candidates[i] == cur) { idx = i; break; }
    }
    const std::string next = candidates[(idx + 1) % candidates.size()];

    if (!pipeline_->setAudioDevice(next)) {
        showOsd("音频设备切换失败", 1500, 0);
        return;
    }

    // OSD 过长时截断，避免整屏被设备名占满
    std::string label = next.empty() ? std::string("默认设备") : next;
    if (label.size() > 40) label = label.substr(0, 37) + "...";
    showOsd("音频设备: " + label, 1500, 0);
    MNP_LOGI_OUT("Audio", "device.switched device=%s",
                 next.empty() ? "(default)" : next.c_str());
}

// 【多端点实开暴露的缺口修补】文本命令路径的具名选择。
// 为什么不能把请求串直接喂给后端：后端拿不到匹配时会**静默回退默认端点**
// （既定的安全行为，启动配置路径适用——用户至少知道自己配了啥），但命令路径
// 里那是撒谎：客户端发 `audio_device 蓝牙` 拿到 OK，声音却还在扬声器上。
// 所以这里先在**本机活动渲染端点**里解析（与两个后端同一个纯函数
// resolveEndpointIndex：id 优先、其次友好名全等），命中才切，且**用 id 落地**
// ——友好名可能重复或被驱动改名，id 才是端点本身。
// 外部文件的唯一入口：拖放与 loadfile 文本命令都汇到这里。
// sink 由 main 注入（播放列表归 main 所有）；没注入时必须**明说**，
// 不能再打一句 "pending" 让日志看起来像成功了。
bool PlayerController::addMediaFile(const std::string& path) {
    if (path.empty()) {
        MNP_LOGW_STREAM_ERR("Playlist", "playlist.add rejected reason=empty_path");
        return false;
    }
    if (!file_sink_) {
        MNP_LOGW_STREAM_ERR("Playlist", "playlist.add rejected reason=no_sink path="
                        << path);
        return false;
    }
    if (!file_sink_(path)) {
        MNP_LOGW_STREAM_ERR("Playlist", "playlist.add rejected reason=sink_refused path=" << path);
        return false;
    }
    MNP_LOGI_STREAM_OUT("Playlist", "playlist.added path=" << path);
    showOsd("已加入播放列表", 1500, 1);
    return true;
}

bool PlayerController::setAudioDeviceByName(const std::string& req) {
    if (!pipeline_ || req.empty()) {
        return false;
    }
    const auto devs = AudioOutput::listDevicesDetailed();
    const int idx = jishi::audio::resolveEndpointIndex(devs, req);
    if (idx < 0) {
        showOsd("音频设备: 未找到 " + req, 1800, 0);
        MNP_LOGW_ERR("Audio", "device.not_matched request=%s action=reject", req.c_str());
        return false;
    }
    if (!pipeline_->setAudioDevice(devs[idx].id)) {
        showOsd("音频设备切换失败", 1500, 0);
        return false;
    }
    std::string label = devs[idx].name;
    if (label.size() > 40) label = label.substr(0, 37) + "...";
    showOsd("音频设备: " + label, 1500, 0);
    MNP_LOGI_OUT("Audio", "device.selected_by_cmd index=%d device=%s", idx,
                 devs[idx].name.c_str());
    return true;
}

void PlayerController::mute() {
    if (!isMuted()) {
        muted_.store(true, std::memory_order_release);
        // 状态变化走日志体系（旧实现的 4 条 printf 是调试残留，绕过级别与限流）
        MNP_LOGI_ERR("Audio", "audio.mute muted=1");
        if (pipeline_) {
            // 静音只切输出增益，不改音量镜像/配置 volume（旧实现调 setVolume(0)
            // 会把配置写 0：静音后换台/退出重启音量归零）。
            pipeline_->setMuted(true);
            // 【关键修复】立即触发一次渲染，确保OSD立即显示
            pipeline_->requestImmediateRender();
        }
        showOsd("🔇 静音", 1000, 0);
    }
}

void PlayerController::unmute() {
    if (isMuted()) {
        muted_.store(false, std::memory_order_release);
        if (pipeline_) {
            pipeline_->setMuted(false);
            // 【关键修复】立即触发一次渲染，确保OSD立即显示
            pipeline_->requestImmediateRender();
        }
        showOsd("🔊 音量: " + std::to_string(getVolume()) + "%", 1000, 0);
    }
}

void PlayerController::toggleSubtitle() {
    // 以管线真实字幕可见性为准取反：切轨/加载字幕会由渲染层自动开启字幕，
    // 私有镜像若独立翻转会在这种情况下首按反向、字幕关不掉。
    if (!pipeline_) return;
    const bool next = !pipeline_->subtitlesVisible();
    pipeline_->toggleSubtitle(next);
    subtitle_show_.store(next, std::memory_order_release);
}

void PlayerController::nextSubtitleTrack() {
    // 循环切换外挂字幕（管线侧完成，OSD 由管线显示）
    if (pipeline_) {
        pipeline_->nextSubtitleTrack();
        subtitle_show_.store(pipeline_->subtitlesVisible(), std::memory_order_release);
    }
}

void PlayerController::setOsdRenderer(void* renderer) {
    if (osd_manager_) {
        osd_manager_->setSubtitleRenderer(static_cast<jishi::render::SubtitleRenderer*>(renderer));
    }
}

bool PlayerController::handleInput(const jishi::platform::MnpEvent& event) {
    using jishi::platform::MnpEventType;
    using jishi::platform::MnpKey;

    if (event.type == MnpEventType::Quit) {
        should_quit_ = true;
        return true;
    }

    // 窗口事件处理
    if (event.type == MnpEventType::Resize) {
        // Renderer 经 drawable 尺寸/viewport 自动处理缩放
        return false;
    }
    if (event.type == MnpEventType::Redraw ||
        event.type == MnpEventType::FocusGained) {
        // 窗口暴露/恢复/获焦点 → 重绘（OpenGL 模式尤为重要）
        if (pipeline_) {
            pipeline_->requestRepaint();
        }
        return false;
    }

    // 键盘事件处理
    if (event.type == MnpEventType::KeyDown) {
        // 多键序列（input.conf `g>g seek 0`）：前缀等待、命中执行、失配回退
        // 普通单键处理。序列前缀优先于同键的单键绑定（文档已注明）。
        if (bindings_.seqCount() > 0) {
            const auto now = std::chrono::steady_clock::now();
            if (!key_seq_.empty() && now > key_seq_deadline_) {
                key_seq_.clear();   // 超时丢弃未完成前缀
            }
            std::vector<unsigned> next = key_seq_;
            next.push_back(KeyBindings::bindingIdFor(event.key, event.mods));
            if (const KeyBindings::SeqBinding* sb = bindings_.seqFor(next)) {
                key_seq_.clear();
                if (sb->action != KeyAction::NONE) {
                    if (executeAction(sb->action) &&
                        (sb->action == KeyAction::SEEK_BACK ||
                         sb->action == KeyAction::SEEK_FWD)) {
                        seek_key_held_ = true;
                        seek_key_ = event.key;
                        seek_key_mods_ = event.mods;
                    }
                } else {
                    for (const auto& seg : sb->chain) {
                        const KeyAction seg_act = KeyBindings::parseCommand(seg);
                        if (seg_act != KeyAction::NONE) {
                            executeAction(seg_act);
                        } else {
                            executeCommandText(seg);
                        }
                    }
                }
                return false;
            }
            if (bindings_.isSeqPrefix(next)) {
                key_seq_ = std::move(next);
                key_seq_deadline_ = now + std::chrono::milliseconds(1200);
                return false;
            }
            key_seq_.clear();   // 不匹配：丢弃前缀，按普通单键继续处理本次按键
        }
        // 自定义键位优先（input.conf）；未绑定则落到下方默认键位
        {
            KeyAction act = bindings_.actionFor(event.key, event.mods);
            if (act != KeyAction::NONE && executeAction(act)) {
                if (act == KeyAction::SEEK_BACK || act == KeyAction::SEEK_FWD) {
                    seek_key_held_ = true;
                    seek_key_ = event.key;
                    seek_key_mods_ = event.mods;
                }
                return false;
            }
            if (act == KeyAction::NONE) {
                // 命令链/原文命令（';' 分隔多条按序执行；单条可为任意命令总线命令）
                const std::vector<std::string>* chain =
                    bindings_.chainFor(event.key, event.mods);
                if (chain) {
                    bool consumed = false;
                    for (const auto& seg : *chain) {
                        const KeyAction seg_act = KeyBindings::parseCommand(seg);
                        if (seg_act != KeyAction::NONE) {
                            consumed = executeAction(seg_act) || consumed;
                            continue;
                        }
                        consumed = executeCommandText(seg) || consumed;
                    }
                    if (consumed) {
                        return false;
                    }
                }
            }
        }

        switch (event.key) {
            case MnpKey::Left:  // 左箭头：后退 SEEK_STEP 秒（seekBy 累积）
                seek_key_held_ = true;
                seek_key_ = event.key;
                seek_key_mods_ = event.mods;
                seekByKey(-SEEK_STEP);
                break;

            case MnpKey::Right:  // 右箭头：前进 SEEK_STEP 秒（seekBy 累积）
                seek_key_held_ = true;
                seek_key_ = event.key;
                seek_key_mods_ = event.mods;
                seekByKey(+SEEK_STEP);
                break;

            case MnpKey::Space:  // 空格：暂停/继续
                MNP_LOGD_OUT("Input", "key.space state=%d", (int)getState());
                if (getState() == PlaybackState::PLAYING) {
                    MNP_LOGD_OUT("Input", "key.action action=pause");
                    pause();
                } else if (getState() == PlaybackState::PAUSED) {
                    MNP_LOGD_OUT("Input", "key.action action=play");
                    play();
                } else {
                    MNP_LOGW_ERR("Input", "key.ignored state=%d "
                                          "reason=not_playing_or_paused", (int)getState());
                }
                break;

            case MnpKey::M:  // M：静音切换
                MNP_LOGD_OUT("Input", "key.mute muted=%d", (int)isMuted());
                if (isMuted()) {
                    unmute();
                } else {
                    mute();
                }
                break;

            case MnpKey::Up:  // 上箭头：音量 +5（上限 150% boost）
                {
                    int new_volume = getVolume() + 5;
                    if (new_volume > 150) new_volume = 150;
                    setVolume(new_volume);
                }
                break;

            case MnpKey::Down:  // 下箭头：音量 -5
                {
                    int new_volume = getVolume() - 5;
                    if (new_volume < 0) new_volume = 0;
                    setVolume(new_volume);
                }
                break;

            case MnpKey::S:  // S：显示/隐藏字幕
                toggleSubtitle();
                break;

            case MnpKey::T:  // T：切换字幕轨道
                nextSubtitleTrack();
                break;

            case MnpKey::I:  // I：显示/隐藏顶栏性能统计（默认隐藏）
                if (pipeline_) pipeline_->toggleStats();
                break;

            case MnpKey::D:  // D：导出脱敏播放诊断报告（当前目录时间戳 JSON）
                exportDiagnosticReport();
                break;

            // 播放控制
            case MnpKey::F:    // F：全屏切换
            case MnpKey::F11:
                if (pipeline_) pipeline_->toggleFullscreen();
                break;

            case MnpKey::V:    // V：窗口缩放模式（适应/填充/拉伸）
                if (pipeline_) pipeline_->cycleViewMode();
                break;

            case MnpKey::P:    // P：截图（PPM）
                if (pipeline_) pipeline_->requestScreenshot();
                break;

            case MnpKey::LeftBracket:   // [：减速
                if (pipeline_) {
                    double sp = pipeline_->getSpeed();
                    // 向下一档收敛：1→0.5→0.25
                    double target = (sp > 1.0) ? 1.0 : (sp > 0.5 ? 0.5 : 0.25);
                    pipeline_->setSpeed(target);
                }
                break;

            case MnpKey::RightBracket:  // ]：加速
                if (pipeline_) {
                    double sp = pipeline_->getSpeed();
                    // 向上一档收敛：<1→1→2→4
                    double target = (sp < 1.0) ? 1.0 : (sp < 2.0 ? 2.0 : 4.0);
                    pipeline_->setSpeed(target);
                }
                break;

            case MnpKey::Period:        // .：帧步进（暂停时）
                if (pipeline_) pipeline_->frameStep();
                break;

            // 【媒体层】切曲意图交给宿主；内核不持有列表
            case MnpKey::PageDown:      // PGDN：下一曲
                requestMediaNav(1);
                break;

            case MnpKey::PageUp:        // PGUP：上一曲
                requestMediaNav(-1);
                break;

            case MnpKey::L:             // L：A-B 循环（设A→设B→清除）
                if (pipeline_) pipeline_->toggleAbLoop();
                break;

            case MnpKey::Hash:          // #：循环切换音轨
                if (pipeline_) pipeline_->switchAudioTrack();
                break;

            case MnpKey::X:             // X：字幕延迟 +0.5s（延后）
                if (pipeline_) pipeline_->adjustSubtitleDelay(0.5);
                break;

            case MnpKey::Z:             // Z：字幕延迟 -0.5s（提前）
                if (pipeline_) pipeline_->adjustSubtitleDelay(-0.5);
                break;

            case MnpKey::Equals:        // +/=：音频延迟 +0.1s（音频延后）
            case MnpKey::Plus:          // 小键盘 +
                if (pipeline_) pipeline_->adjustAudioDelay(0.1);
                break;

            case MnpKey::Minus:         // -：音频延迟 -0.1s（音频提前）
                if (pipeline_) pipeline_->adjustAudioDelay(-0.1);
                break;

            case MnpKey::A:             // A：循环切换音频输出设备
                cycleAudioDevice();
                break;

            case MnpKey::Escape:  // ESC：退出
                should_quit_ = true;
                break;

            default:
                break;
        }

        return true;
    }

    // 松手结算：方向键（或 input.conf 绑到 seek 的键）松开后，补一次
    // 精确 seek 到累积目标。按键按住的自动重复只发 KeyDown（Win32/SDL），
    // 松手才发 KeyUp；X11 自动重复会成对发 KeyRelease/KeyPress——那对伪 KeyUp
    // 由 SeekCoordinator 的静默窗 + req_seq 快照识别后丢弃，不会在连按中途补跳。
    // 单发点按即便到达这里，need_settle 为假时结算也会被丢弃（不多跳一次）。
    if (event.type == MnpEventType::KeyUp) {
        // 按 KeyDown 时记录的 (key,mods) 结算：Ctrl 等修饰键可能先于主键松开，
        // 此时 event.mods 已变，直接用当前 mods 会漏结算或误判为默认方向键。
        if (seek_key_held_ && event.key == seek_key_) {
            const KeyAction act = bindings_.actionFor(seek_key_, seek_key_mods_);
            const bool seek_key =
                (act == KeyAction::SEEK_BACK || act == KeyAction::SEEK_FWD) ||
                (act == KeyAction::NONE &&
                 (seek_key_ == MnpKey::Left || seek_key_ == MnpKey::Right));
            if (seek_key) {
                // 【seek 时序台账】KeyUp 到达用户态：Win32 WM_KEYUP 不自带硬件
                // 时间戳（available=0），本行 t_ms 即用户态可见的松手时刻。
                jishi::pipeline::seektrace::log("keyup", 0, 0, "hw_ts=unavailable");
                if (pipeline_) pipeline_->seekSettle();
            }
            seek_key_held_ = false;
        }
        return true;
    }

    // 拖放文件（Win32 WM_DROPFILES / X11 XDND 都已生产者）→ 接入播放列表。
    // 之前这里只 printf "playlist wiring pending"：能力看起来通了，实际什么都没发生。
    if (event.type == MnpEventType::DropFile) {
        return addMediaFile(event.drop_path);
    }

    return false;
}

// ===================================================================
// 控制命令总线执行：插件 exec_command 命令最终落地处。
// 调用线程 = 渲染线程（PluginManager 经 SDL 事件投递后由 handleEvents 消费）。
// ===================================================================
bool PlayerController::executeCommandText(const std::string& cmd) {
    ParsedCommand pc = CommandBus::parse(cmd);
    if (!pc.ok) {
        MNP_LOGW_STREAM_ERR("IPC", "command.invalid text='" << cmd << "'");
        return false;
    }
    return executeCommand(pc);
}

bool PlayerController::executeGesture(const std::string& dir) {
    std::string d = dir;
    for (char& c : d) {
        c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    }
    const KeyBindings::SeqBinding* gb = bindings_.gestureFor(d);
    if (gb) {
        if (gb->action != KeyAction::NONE) return executeAction(gb->action);
        bool any = false;
        for (const auto& seg : gb->chain) {
            const KeyAction a = KeyBindings::parseCommand(seg);
            if (a != KeyAction::NONE) any = executeAction(a) || any;
            else any = executeCommandText(seg) || any;
        }
        return any;
    }
    if (d.empty()) return false;
    if (d == "UP") {
        setVolume(getVolume() + 5);
        return true;
    }
    if (d == "DOWN") {
        setVolume(getVolume() - 5);
        return true;
    }
    if (!pipeline_) return false;
    if (d == "LEFT") return executeCommandText("seek_by -10");
    if (d == "RIGHT") return executeCommandText("seek_by 10");
    return false;
}

std::vector<std::string> PlayerController::customMenuLabels() const {
    std::vector<std::string> out;
    const auto& items = bindings_.menuItems();
    out.reserve(items.size());
    for (const auto& it : items) out.push_back(it.label);
    return out;
}

bool PlayerController::runCustomMenuItem(int index) {
    const auto& items = bindings_.menuItems();
    if (index < 0 || static_cast<size_t>(index) >= items.size()) return false;
    // 与键位命令链同一套执行语义：';' 分隔，每段先试动作名再走命令总线。
    const std::string& cmd = items[static_cast<size_t>(index)].command;
    bool any = false;
    std::stringstream ss(cmd);
    std::string seg;
    while (std::getline(ss, seg, ';')) {
        const size_t a = seg.find_first_not_of(" \t\r\n");
        if (a == std::string::npos) continue;
        const size_t b = seg.find_last_not_of(" \t\r\n");
        seg = seg.substr(a, b - a + 1);
        const KeyAction act = KeyBindings::parseCommand(seg);
        if (act != KeyAction::NONE) any = executeAction(act) || any;
        else any = executeCommandText(seg) || any;
    }
    return any;
}

bool PlayerController::executeCommand(const ParsedCommand& pc) {
    if (!pipeline_) return false;

    switch (pc.type) {
        case ParsedCommand::Type::PLAY:
            play();
            return true;
        case ParsedCommand::Type::PAUSE:
            pause();
            return true;
        case ParsedCommand::Type::TOGGLE:
            return executeAction(KeyAction::PLAY_PAUSE);
        case ParsedCommand::Type::QUIT:
            should_quit_ = true;
            return true;

        case ParsedCommand::Type::SEEK: {
            double duration = pipeline_->getDuration();
            constexpr double EPSILON = 0.1;
            double t = pc.arg;
            if (duration > EPSILON) {
                t = clamp(t, 0.0, duration - EPSILON);
            } else if (t < 0.0) {
                t = 0.0;
            }
            seek(t);
            return true;
        }
        case ParsedCommand::Type::SEEK_BY: {
            // 基准由管线决定（max(显示位置, 上次请求目标)）：关键帧模式落点 K
            // 落后目标一个 GOP 时，按显示位置累加会原地踏步。
            pipeline_->seekBy(pc.arg);
            return true;
        }
        case ParsedCommand::Type::VOLUME:
            setVolume(static_cast<int>(std::lround(pc.arg)));
            return true;
        case ParsedCommand::Type::SPEED:
            pipeline_->setSpeed(clamp(pc.arg, 0.25, 4.0));
            return true;

        case ParsedCommand::Type::SCREENSHOT: {
            if (pc.str.empty()) return executeAction(KeyAction::SCREENSHOT);
            const size_t bar = pc.str.find('|');
            const std::string fmt = pc.str.substr(0, bar);
            const std::string mode =
                (bar == std::string::npos) ? std::string() : pc.str.substr(bar + 1);
            pipeline_->requestScreenshot(fmt, mode != "video");
            return true;
        }
        case ParsedCommand::Type::FULLSCREEN: return executeAction(KeyAction::FULLSCREEN);
        case ParsedCommand::Type::VIEW_MODE:  return executeAction(KeyAction::VIEW_MODE);
        case ParsedCommand::Type::SUB_TOGGLE: return executeAction(KeyAction::SUB_TOGGLE);
        case ParsedCommand::Type::SUB_TRACK:  return executeAction(KeyAction::SUB_TRACK);
        case ParsedCommand::Type::AUDIO_TRACK:return executeAction(KeyAction::AUDIO_TRACK);

        case ParsedCommand::Type::SUB_TRACK_SET: {
            const int idx = static_cast<int>(pc.arg);
            if (idx >= 0 && static_cast<size_t>(idx) >= pipeline_->getSubtitleTrackCount()) {
                showOsd("字幕轨越界", 1500, 1);
                return false;
            }
            pipeline_->switchSubtitle(idx);
            showOsd(idx < 0 ? "字幕: 关"
                            : ("字幕: " + pipeline_->getSubtitleTrackName(idx)),
                    1500, 1);
            return true;
        }
        case ParsedCommand::Type::AUDIO_TRACK_SET: {
            const int idx = static_cast<int>(pc.arg);
            if (idx < 0 || idx >= pipeline_->getAudioTrackCount()) {
                showOsd("音轨越界", 1500, 1);
                return false;
            }
            if (!pipeline_->switchAudioTrack(idx)) {
                showOsd("音轨切换失败", 1500, 1);
                return false;
            }
            showOsd("音轨: " + pipeline_->getAudioTrackName(idx), 1500, 1);
            return true;
        }
        case ParsedCommand::Type::AUDIO_DELAY:
            pipeline_->setAudioDelay(pc.arg);
            return true;
        case ParsedCommand::Type::AUDIO_DELAY_BY:
            pipeline_->adjustAudioDelay(pc.arg);
            return true;
        case ParsedCommand::Type::SUB_DELAY:
            pipeline_->setSubtitleDelay(pc.arg);
            return true;
        case ParsedCommand::Type::SUB_DELAY_BY:
            pipeline_->adjustSubtitleDelay(pc.arg);
            return true;
        case ParsedCommand::Type::SUB_SCALE:
        case ParsedCommand::Type::SUB_OUTLINE:
        case ParsedCommand::Type::SUB_COLOR:
        case ParsedCommand::Type::SUB_FONT: {
            const char* key = nullptr;
            const char* label = nullptr;
            switch (pc.type) {
                case ParsedCommand::Type::SUB_SCALE:   key = "font_scale"; label = "字幕字号"; break;
                case ParsedCommand::Type::SUB_OUTLINE: key = "outline";    label = "字幕描边"; break;
                case ParsedCommand::Type::SUB_COLOR:   key = "color";      label = "字幕颜色"; break;
                default:                               key = "font";       label = "字幕字体"; break;
            }
            if (!pipeline_->setSubtitleStyle(key, pc.str)) {
                showOsd("字幕样式设置失败", 1500, 1);
                return false;
            }
            showOsd(pc.str.empty() ? (std::string(label) + ": 默认")
                                   : (std::string(label) + ": " + pc.str),
                    1500, 1);
            return true;
        }
        case ParsedCommand::Type::FRAME_STEP: return executeAction(KeyAction::FRAME_STEP);
        case ParsedCommand::Type::AB_LOOP:    return executeAction(KeyAction::AB_LOOP);
        case ParsedCommand::Type::NEXT:       return executeAction(KeyAction::ITEM_NEXT);
        case ParsedCommand::Type::PREV:       return executeAction(KeyAction::ITEM_PREV);

        case ParsedCommand::Type::OSD:
            showOsd(pc.str, 2000, 0);
            return true;

        case ParsedCommand::Type::AUDIO_DEVICE_NEXT:
            return executeAction(KeyAction::AUDIO_DEVICE);

        case ParsedCommand::Type::AUDIO_DEVICE_DEFAULT:
            if (!pipeline_->setAudioDevice("")) {
                showOsd("音频设备切换失败", 1500, 1);
                return false;
            }
            showOsd("音频设备: 默认设备", 1500, 1);
            return true;

        case ParsedCommand::Type::AUDIO_DEVICE:
            return setAudioDeviceByName(pc.str);

        case ParsedCommand::Type::LOADFILE:
            return addMediaFile(pc.str);

        case ParsedCommand::Type::DIAG_EXPORT:
            return exportDiagnosticReport();

        case ParsedCommand::Type::PLAYLIST_ADD: {
            std::string url, title;
            jishi::control::splitUrlTitle(pc.str, &url, &title);
            if (!pipeline_->playlistAdd(url, title)) {
                showOsd("加入列表失败", 1500, 1);
                return false;
            }
            showOsd("已加入列表", 1500, 1);
            return true;
        }
        case ParsedCommand::Type::PLAYLIST_INSERT: {
            std::string url, title;
            jishi::control::splitUrlTitle(pc.str, &url, &title);
            if (!pipeline_->playlistInsert(static_cast<int>(pc.arg), url, title)) {
                showOsd("插入列表失败", 1500, 1);
                return false;
            }
            showOsd("已插入列表", 1500, 1);
            return true;
        }
        case ParsedCommand::Type::PLAYLIST_REMOVE:
            if (!pipeline_->playlistRemove(static_cast<int>(pc.arg))) {
                showOsd("移除失败", 1500, 1);
                return false;
            }
            showOsd("已移除", 1500, 1);
            return true;
        case ParsedCommand::Type::PLAYLIST_PLAY:
            if (!pipeline_->playlistPlayIndex(static_cast<int>(pc.arg))) {
                showOsd("下标越界", 1500, 1);
                return false;
            }
            return true;
        case ParsedCommand::Type::PLAYLIST_CLEAR:
            if (!pipeline_->playlistClear()) {
                showOsd("清空失败", 1500, 1);
                return false;
            }
            showOsd("列表已清空", 1500, 1);
            return true;
        case ParsedCommand::Type::PLAYLIST_SHUFFLE:
            if (!pipeline_->playlistShuffle(static_cast<unsigned>(pc.arg))) {
                showOsd("随机播放失败", 1500, 1);
                return false;
            }
            showOsd("列表已随机", 1500, 1);
            return true;
        case ParsedCommand::Type::PLAYLIST_SORT:
            if (!pipeline_->playlistSort()) {
                showOsd("排序失败", 1500, 1);
                return false;
            }
            showOsd("列表已按路径排序", 1500, 1);
            return true;
        case ParsedCommand::Type::PLAYLIST_REPEAT: {
            static const char* names[] = {"循环: 关", "循环: 列表", "循环: 单曲"};
            const int mode = static_cast<int>(pc.arg);
            if (!pipeline_->playlistSetRepeat(mode)) {
                showOsd("切换循环失败", 1500, 1);
                return false;
            }
            showOsd(mode < 0 ? "循环模式已切换"
                             : names[mode >= 0 && mode <= 2 ? mode : 0], 1500, 1);
            return true;
        }
        case ParsedCommand::Type::PLAYLIST_SAVE:
            if (!pipeline_->playlistSave(pc.str)) {
                showOsd("列表保存失败", 1500, 1);
                return false;
            }
            showOsd(pc.str.empty() ? "列表已保存" : ("已保存: " + pc.str), 1500, 1);
            return true;
        case ParsedCommand::Type::PLAYLIST_LOAD:
            if (!pipeline_->playlistLoad(pc.str)) {
                showOsd("列表载入失败", 1500, 1);
                return false;
            }
            showOsd("列表已载入", 1500, 1);
            return true;

        case ParsedCommand::Type::CHAPTER_NEXT: {
            const double now = pipeline_->getCurrentTime();
            const int n = pipeline_->chapterCount();
            for (int i = 0; i < n; ++i) {
                const double s = pipeline_->chapterStartTime(i);
                if (s > now + 0.25) {
                    pipeline_->seek(s);
                    showOsd("章节 " + std::to_string(i + 1) + "/" +
                            std::to_string(n), 1500, 1);
                    return true;
                }
            }
            showOsd("无下一章节", 1500, 1);
            return false;
        }
        case ParsedCommand::Type::CHAPTER_PREV: {
            const double now = pipeline_->getCurrentTime();
            const int n = pipeline_->chapterCount();
            // 与 mpv 同语义：当前章节开头 2.5s 内再按回上一章，否则回本章开头
            for (int i = n - 1; i >= 0; --i) {
                const double s = pipeline_->chapterStartTime(i);
                if (s < now - 2.5) {
                    pipeline_->seek(s);
                    showOsd("章节 " + std::to_string(i + 1) + "/" +
                            std::to_string(n), 1500, 1);
                    return true;
                }
            }
            showOsd("无上一章节", 1500, 1);
            return false;
        }
        case ParsedCommand::Type::CHAPTER_SEEK: {
            const int idx = static_cast<int>(pc.arg);
            const double s = pipeline_->chapterStartTime(idx);
            if (idx < 0 || s < 0.0) {
                showOsd("章节越界", 1500, 1);
                return false;
            }
            pipeline_->seek(s);
            showOsd("章节 " + std::to_string(idx + 1), 1500, 1);
            return true;
        }

        default:
            return false;
    }
}

// 状态查询（插件 query_state 落地处；path/title 由 PluginManager 提供）
std::string PlayerController::queryState(const std::string& key) {
    if (!pipeline_) return std::string();
    if (key == "pos") {
        // 【内核口径】对外位置钳在 [0, duration]：EOF 后内部时钟可能继续走，
        // 但 UI/宿主看到的播放位置不应越过片长。
        double t = pipeline_->getCurrentTime();
        const double d = pipeline_->getDuration();
        if (t < 0) t = 0;
        if (d > 0 && t > d) t = d;
        char buf[32];
        snprintf(buf, sizeof(buf), "%.3f", t);
        return std::string(buf);
    }
    if (key == "dur") {
        char buf[32];
        snprintf(buf, sizeof(buf), "%.3f", pipeline_->getDuration());
        return std::string(buf);
    }
    if (key == "volume") return std::to_string(getVolume());
    if (key == "speed") {
        char buf[32];
        snprintf(buf, sizeof(buf), "%.3f", pipeline_->getSpeed());
        return std::string(buf);
    }
    if (key == "paused") return (getState() == PlaybackState::PAUSED) ? "1" : "0";
    // 【内核 API v1】片尾状态（keep-open/自然 EOF）；供任意语言前端读
    if (key == "eof") return pipeline_->eofReached() ? "1" : "0";
    if (key == "audio_device") return pipeline_->currentAudioDevice();
    if (key == "audio_delay") {
        char buf[32];
        snprintf(buf, sizeof(buf), "%.3f", pipeline_->getAudioDelay());
        return std::string(buf);
    }
    if (key == "sub_delay") {
        char buf[32];
        snprintf(buf, sizeof(buf), "%.3f", pipeline_->getSubtitleDelay());
        return std::string(buf);
    }
    // 音轨/外挂字幕清单（按索引选轨命令的配套查询；单行 JSON）
    if (key == "track_list") return pipeline_->trackListJson();
    // 播放列表运行时状态（宿主注入 sink；单行 JSON，含 URL，仅本机可信通道）
    if (key == "playlist") return pipeline_->playlistJson();
    // 容器章节与元数据（单行 JSON；媒体文件自带的展示信息，仅本机可信通道）
    if (key == "chapters") return pipeline_->chaptersJson();
    if (key == "meta") return pipeline_->mediaMetaJson();
    // 全部流的可展示信息（codec/语言/宽高/帧率/采样率/声道；单行 JSON）
    if (key == "streams") return pipeline_->streamsJson();
    // 【嵌入式前端·窗口自适应】视频原始尺寸导出
    //（QueryState 键集见 render_loop_driver.cpp 的 kStateKeys，两处需同步；
    //  IPC 经 AsyncPipeline::stateProviderThunk 直连本函数）
    if (key == "width") return std::to_string(pipeline_->getVideoWidth());
    if (key == "height") return std::to_string(pipeline_->getVideoHeight());
    // 【诊断指标】只读实时快照（单一实现见 pipeline/metrics_state.h，不写日志、不落盘）：
    // rendered/dropped 为实例生命周期累计（load/换台/stop 不复位），sync_diff 为最近一次
    // 有效同步判定余量，queue 为当前视频帧队列深度；fps/耗时/后端为结构化运行指标。
    // 键集与 render_loop_driver.cpp kStateKeys 共用一个常量，IPC state 与嵌入宿主同口径。
    std::string diag_value;
    if (jishi::pipeline::queryDiagnosticState(
            *pipeline_, key.c_str(),
            (getState() == PlaybackState::PAUSED) ? 1 : 0,
            pipeline_->eofReached() ? 1 : 0, &diag_value)) {
        return diag_value;
    }
    return std::string();
}

bool PlayerController::exportDiagnosticReport(const std::string& path) {
    if (!pipeline_) return false;
    const std::string target = path.empty() ? diagDefaultReportPath() : path;
    const std::string json = diagReportLineFromQuery(
        [this](const char* key) { return queryState(key ? key : ""); });
    const bool ok = diagWriteReportFile(target, json);
    if (ok) {
        const size_t sep = target.find_last_of("/\\");
        const std::string name = (sep == std::string::npos) ? target : target.substr(sep + 1);
        showOsd("已导出诊断: " + name, 2000, 1);
    } else {
        showOsd("诊断报告导出失败", 1500, 1);
    }
    return ok;
}

}}
