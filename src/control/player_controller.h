#ifndef PLAYER_CONTROLLER_H
#define PLAYER_CONTROLLER_H

#include <atomic>
#include <chrono>
#include <functional>
#include <string>
#include <vector>

// 前向声明，避免循环依赖
#include "common/i_pipeline.h"
#include "control/key_bindings.h"
#include "core/plugin/command_bus.h"
#include "platform/mnp_event.h"  // 平台无关事件

namespace jishi { namespace subtitle {
    class OsdManager;
}}

namespace jishi { namespace control {
    
    // 播放状态枚举
    enum class PlaybackState {
        STOPPED,    // 停止
        PLAYING,    // 播放中
        PAUSED      // 暂停
    };
    
    class PlayerController {
    public:
        PlayerController(jishi::pipeline::IPipeline* pipeline, jishi::subtitle::OsdManager* osd_manager = nullptr);
        ~PlayerController();
        
        // 处理输入事件（键盘、鼠标等；平台无关事件，
        // SDL_Event 不再进入控制器层）
        bool handleInput(const jishi::platform::MnpEvent& event);
        
        // 检查是否应该退出
        bool shouldQuit() const { return should_quit_; }
        
        // 获取当前播放状态
        PlaybackState getState() const { return state_.load(std::memory_order_acquire); }
        void setState(PlaybackState state) { state_.store(state, std::memory_order_release); }

        // 【媒体边界】下一曲/上一曲由宿主/媒体层处理：控制器只把意图交给
        // handler（handler 通常停当前会话，由宿主选下一条 URL 再播）。
        // 未设置 handler 时 next/prev 命令返回未处理，内核不持有列表。
        void setMediaNavHandler(std::function<void(int)> handler) {
            media_nav_ = std::move(handler);
        }
        // 控制栏上一/下一频道：与 PgUp/PgDn 走同一条媒体边界
        void mediaNav(int delta) { requestMediaNav(delta); }
        
        // 播放控制方法
        void play();
        void pause();
        void stop();
        
        // SEEK
        void seek(double timestamp);
        
        // OSD 显示（供 Pipeline 调用）
        void showOsd(const std::string& text, int duration_ms = 1000, int position = 0);
        
        // 音量控制方法
        void setVolume(int volume);  // 0-150（>100 为 boost）
        // 续播音量恢复：与 setVolume 同口径（钳 0..150、同步镜像与管线/设备），
        // 但启动恢复不是用户操作，不弹 OSD。
        void restoreVolume(int volume);
        void mute();
        void unmute();
        // 循环切换音频输出设备（默认 → 设备1 → 设备2 → ... → 默认）
        void cycleAudioDevice();
        // 【多端点】文本命令路径的具名选择（audio_device <name|id>）：
        // 只接受能在本机活动端点里解析到的请求，否则拒（不静默回退默认）
        bool setAudioDeviceByName(const std::string& req);

        // 把外部文件接入播放列表。拖放（WM_DROPFILES / XDND）与文本命令
        // loadfile 共用这一个入口 ⇒ IPC/插件与 GUI 手势语义一致，不会出现"只有
        // 窗口能用"。播放列表归 main 所有，故由 main 注入 sink。
        using FileSink = std::function<bool(const std::string& path)>;
        void setFileSink(FileSink sink) { file_sink_ = std::move(sink); }
        bool addMediaFile(const std::string& path);

        int getVolume() const { return volume_.load(std::memory_order_acquire); }
        bool isMuted() const { return muted_.load(std::memory_order_acquire); }
        
        // 字幕控制方法
        void toggleSubtitle();
        void nextSubtitleTrack();

        // 测试取证（只读）：字幕镜像当前值。B5-A 换会话复位回归钉用。
        bool subtitleShowForTest() const { return subtitle_show_; }
        
        // 设置 OSD Renderer（从 Pipeline 调用）
        void setOsdRenderer(void* renderer);

        // 控制命令总线：文本命令执行（插件 exec_command 命令最终落地处；
        // 命令在渲染线程被调用）。返回 false=解析失败或命令未被执行。
        bool executeCommandText(const std::string& cmd);
        bool executeCommand(const ParsedCommand& cmd);

        // 鼠标手势动作（dir：UP/DOWN/LEFT/RIGHT，大小写不敏感）：
        // input.conf 的 GESTURE_* 绑定优先，否则内置默认（左右 ±10s、上下音量 ±5）。
        bool executeGesture(const std::string& dir);

        // 右键上下文菜单自定义项（input.conf MENU 标签 :: 命令）
        std::vector<std::string> customMenuLabels() const;
        bool runCustomMenuItem(int index);

        // 状态查询（插件 query_state 落地处；未知 key 返回空串）
        std::string queryState(const std::string& key);

        // 导出脱敏诊断报告（UI/命令/键位共用；空 path 默认当前目录时间戳文件）。
        bool exportDiagnosticReport(const std::string& path = std::string());
        
    private:
        // 自定义键位动作分发（input.conf）；返回 false=未处理（走默认键位）
        bool executeAction(KeyAction action);
        // 方向键/自定义键位的相对 seek：走 seekBy（intent 累积，
        // 关键帧落点重锚不会让连发原地打转），并显示目标时刻 OSD。
        void seekByKey(double delta);
        bool requestMediaNav(int delta);
        std::function<void(int)> media_nav_;

        jishi::pipeline::IPipeline* pipeline_;
        FileSink file_sink_;   // 外部文件入口（main 注入，指向播放列表）
        jishi::subtitle::OsdManager* osd_manager_ = nullptr;  // OSD 管理器
        bool should_quit_ = false;
        // 跨线程读写（渲染/输入线程与 IPC 状态查询）：原子读写避免无锁竞争
        std::atomic<PlaybackState> state_{PlaybackState::STOPPED};

        // 键位绑定表（~/.jishi_player_input.conf，未配置则全默认）
        KeyBindings bindings_;
        // 多键序列（input.conf `g>g ...`）的未完成前缀与超时点：超过 1.2s
        // 无后续键即丢弃该前缀，避免残留状态吞掉后续按键。
        std::vector<unsigned> key_seq_;
        std::chrono::steady_clock::time_point key_seq_deadline_{};
        // KeyDown 触发 seek 累积时的 (key,mods)：KeyUp 时修饰键可能已先松开，
        // 结算必须按按下时的绑定判定，避免漏结算或误判成无修饰默认键。
        bool seek_key_held_ = false;
        jishi::platform::MnpKey seek_key_ = jishi::platform::MnpKey::Empty;
        unsigned seek_key_mods_ = jishi::platform::MnpModNone;
        int osd_duration_ms_ = 0;  // 配置覆盖值（0=沿用调用方时长）
        
        // 音量状态
        std::atomic<int> volume_{100};  // 0-150（>100 为软件增益 boost，口径见 setVolume）
        std::atomic<bool> muted_{false};
        // 字幕显示镜像（随本控制器/会话存活；不能用函数内 static，否则管线
        // 重建后新会话默认显示，镜像仍记隐藏，T 键首按语义反）
        std::atomic<bool> subtitle_show_{true};
        
        // SEEK 步长（秒）
        static constexpr double SEEK_STEP = 5.0;
    };
}}

#endif
