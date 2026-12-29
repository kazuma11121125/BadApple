#include <iostream>
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <vector>
#include <string>
#include <unistd.h>
#include <opencv2/opencv.hpp>
#include <SFML/Audio.hpp>
#include <thread>
#include <mutex>
#include <chrono>
#include <atomic>
#include <omp.h>
#include <fmt/core.h>
#include <sys/ioctl.h>
#include <poll.h>
#include <cerrno>
#include <cmath>
#include <csignal>
#include <charconv>
#include <utility>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <cstdlib>
#include <sys/stat.h>
#include <sys/wait.h>
#include <termios.h>

constexpr float volume = 30.0f;
constexpr float speed = 1.0f;
constexpr float sleep_value = -1;//待機時間
const std::string FILENAME = "tadakimi.mp4"; // 動画ファイル名
constexpr float FONT_CORRECTION = 2.76f; // フォントアスペクト比補正
constexpr int MAX_RENDER_WIDTH = 4000;   // 描画幅上限（ターミナル描画速度の限界）
constexpr int COLOR_TOLERANCE = 0; // 余裕があるときのチャンネル差の許容値（0で元の色そのまま）
constexpr int MAX_COLOR_TOLERANCE = 20; // 重いフレームで許容値を上げる上限（COLOR_TOLERANCEと同じ値で自動調整なし）
constexpr double MIN_SEND_TIME_RATIO = 0.5;  // 1フレームの時間のうち端末への送信に使う割合（上げると高画質、下げると滑らか）
constexpr double MAX_SEND_TIME_RATIO = 0.65; // 端末に余裕があるときの上限（MINと同じ値で自動調整なし）
constexpr size_t FRAME_RING_CAPACITY = 64; // SPSCリングバッファ容量

const bool is_debug = true; // デバッグモード

// 全スレッド共通の停止要求。シグナルハンドラからも設定する
std::atomic<bool> stop_requested{false};
static_assert(std::atomic<bool>::is_always_lock_free, "シグナルハンドラで使うためロックフリーが必要");
volatile std::sig_atomic_t received_signal = 0;

// 再生中だけ端末の出力変換（改行をCRLFにする等）を切り、送信を軽くする。出力は改行を含まないので表示は変わらない。
class RawOutput {
public:
    void enable() {
        // バックグラウンドで設定を変えると停止させられるため、前面にいるときだけ行う
        if (tcgetpgrp(STDOUT_FILENO) != getpgrp() || tcgetattr(STDOUT_FILENO, &original_) != 0) return;
        if (!(original_.c_oflag & OPOST)) return;
        termios raw = original_;
        raw.c_oflag &= ~static_cast<tcflag_t>(OPOST);
        enabled_ = 1; // 変更直後にシグナルが来ても戻せるよう先に記録する
        if (tcsetattr(STDOUT_FILENO, TCSANOW, &raw) != 0) enabled_ = 0;
    }
    // シグナルハンドラからも呼ぶ
    void restore() {
        if (!enabled_) return;
        enabled_ = 0;
        tcsetattr(STDOUT_FILENO, TCSANOW, &original_);
    }
private:
    termios original_{};
    volatile std::sig_atomic_t enabled_ = 0;
};
RawOutput raw_output;

// 1回目は通常の終了処理で端末の設定を戻す。端末が詰まって終われないときは2回目で強制終了する。
extern "C" void handleStopSignal(int signal_number) {
    if (received_signal != 0) {
        raw_output.restore();
        std::signal(signal_number, SIG_DFL);
        std::raise(signal_number);
        return;
    }
    received_signal = signal_number;
    stop_requested.store(true);
}

struct TimedFrame {
    cv::Mat image;
    double pts = 0;
    size_t index = 0;
};

// 変換済みで書き込みを待つ1フレーム分の出力
struct EncodedFrame {
    std::string packet;
    double pts = 0, encode_ms = 0;
    size_t index = 0, patch_bytes = 0, dropped = 0, budget = 0;
    int tolerance = 0;
};

// ─── SPSC リングバッファ（要素をswapで転送。実容量は capacity-1） ────────
template <class T>
class SpscRing {
public:
    explicit SpscRing(size_t capacity)
        : buf_(capacity), cap_(capacity) {}

    // 使用開始前に全スロットを初期化する（独立した画像バッファの事前確保用）
    template <class F>
    void init_all(F&& init) {
        for (auto& slot : buf_) init(slot);
    }

    bool try_push(T& item) {
        const size_t head = head_.load(std::memory_order_relaxed);
        const size_t next = inc(head);
        if (next == tail_.load(std::memory_order_acquire)) return false;
        std::swap(buf_[head], item);
        head_.store(next, std::memory_order_release);
        return true;
    }

    bool try_pop(T& out) {
        const size_t tail = tail_.load(std::memory_order_relaxed);
        if (tail == head_.load(std::memory_order_acquire)) return false;
        std::swap(out, buf_[tail]);
        tail_.store(inc(tail), std::memory_order_release);
        return true;
    }

    size_t size_approx() const {
        const size_t head = head_.load(std::memory_order_acquire);
        const size_t tail = tail_.load(std::memory_order_acquire);
        return (head >= tail) ? (head - tail) : (cap_ - tail + head);
    }

private:
    size_t inc(size_t idx) const { return (idx + 1 == cap_) ? 0 : idx + 1; }
    std::vector<T> buf_;
    const size_t cap_;
    alignas(64) std::atomic<size_t> head_{0};
    alignas(64) std::atomic<size_t> tail_{0};
};

// ターミナルサイズを取得
int getTermHeight() {
    struct winsize w{};
    ioctl(STDOUT_FILENO, TIOCGWINSZ, &w);
    return w.ws_row > 0 ? w.ws_row : 60;
}

int getTermWidth() {
    struct winsize w{};
    ioctl(STDOUT_FILENO, TIOCGWINSZ, &w);
    return w.ws_col > 0 ? w.ws_col : 200;
}

inline void resize(const cv::Mat& src, cv::Mat& dst, int new_height, int new_width) {
    cv::resize(src, dst, cv::Size(new_width, new_height), 0, 0, cv::INTER_NEAREST);
}

// 0〜255の整数を文字列化したルックアップテーブル（snprintf完全排除）
struct IntToStr {
    char data[256][4]; // 最大"255" + null
    uint8_t len[256];
    constexpr IntToStr() : data{}, len{} {
        for (int i = 0; i < 256; ++i) {
            int pos = 0;
            if (i >= 100) {
                data[i][pos++] = '0' + (i / 100);
                data[i][pos++] = '0' + ((i / 10) % 10);
                data[i][pos++] = '0' + (i % 10);
            } else if (i >= 10) {
                data[i][pos++] = '0' + (i / 10);
                data[i][pos++] = '0' + (i % 10);
            } else {
                data[i][pos++] = '0' + i;
            }
            data[i][pos] = '\0';
            len[i] = pos;
        }
    }
};

static constexpr IntToStr INT_STR{};

// 座標は256以上もスタック上で文字列化する
inline void appendNumber(std::string& out, int value) {
    char buf[16];
    const auto result = std::to_chars(buf, buf + sizeof(buf), value);
    out.append(buf, result.ptr - buf);
}

inline void appendCursorMove(std::string& out, int row, int col) {
    out.append("\033[");
    appendNumber(out, row);
    out.push_back(';');
    appendNumber(out, col);
    out.push_back('H');
}

// エスケープシーケンスを高速に組み立てる（snprintf不使用、スタックバッファによる最適化）
inline void appendFgBg(std::string& line, int fg_r, int fg_g, int fg_b, int bg_r, int bg_g, int bg_b) {
    char buf[64];
    char* ptr = buf;
    std::memcpy(ptr, "\033[38;2;", 7);
    ptr += 7;
    std::memcpy(ptr, INT_STR.data[fg_r], INT_STR.len[fg_r]);
    ptr += INT_STR.len[fg_r];
    *ptr++ = ';';
    std::memcpy(ptr, INT_STR.data[fg_g], INT_STR.len[fg_g]);
    ptr += INT_STR.len[fg_g];
    *ptr++ = ';';
    std::memcpy(ptr, INT_STR.data[fg_b], INT_STR.len[fg_b]);
    ptr += INT_STR.len[fg_b];
    std::memcpy(ptr, ";48;2;", 6);
    ptr += 6;
    std::memcpy(ptr, INT_STR.data[bg_r], INT_STR.len[bg_r]);
    ptr += INT_STR.len[bg_r];
    *ptr++ = ';';
    std::memcpy(ptr, INT_STR.data[bg_g], INT_STR.len[bg_g]);
    ptr += INT_STR.len[bg_g];
    *ptr++ = ';';
    std::memcpy(ptr, INT_STR.data[bg_b], INT_STR.len[bg_b]);
    ptr += INT_STR.len[bg_b];
    *ptr++ = 'm';
    line.append(buf, ptr - buf);
}

inline void appendFg(std::string& line, int r, int g, int b) {
    char buf[32];
    char* ptr = buf;
    std::memcpy(ptr, "\033[38;2;", 7);
    ptr += 7;
    std::memcpy(ptr, INT_STR.data[r], INT_STR.len[r]);
    ptr += INT_STR.len[r];
    *ptr++ = ';';
    std::memcpy(ptr, INT_STR.data[g], INT_STR.len[g]);
    ptr += INT_STR.len[g];
    *ptr++ = ';';
    std::memcpy(ptr, INT_STR.data[b], INT_STR.len[b]);
    ptr += INT_STR.len[b];
    *ptr++ = 'm';
    line.append(buf, ptr - buf);
}

inline void appendBg(std::string& line, int r, int g, int b) {
    char buf[32];
    char* ptr = buf;
    std::memcpy(ptr, "\033[48;2;", 7);
    ptr += 7;
    std::memcpy(ptr, INT_STR.data[r], INT_STR.len[r]);
    ptr += INT_STR.len[r];
    *ptr++ = ';';
    std::memcpy(ptr, INT_STR.data[g], INT_STR.len[g]);
    ptr += INT_STR.len[g];
    *ptr++ = ';';
    std::memcpy(ptr, INT_STR.data[b], INT_STR.len[b]);
    ptr += INT_STR.len[b];
    *ptr++ = 'm';
    line.append(buf, ptr - buf);
}

// ハーフブロック方式: 1セルで縦2ピクセルを表現
// ▀ (U+2580) の前景色=上ピクセル、背景色=下ピクセル
static const char HALF_BLOCK[] = "\xe2\x96\x80"; // UTF-8 for ▀ (3 bytes)

struct CellColor { uint32_t fg, bg; };
constexpr uint32_t UNDRAWN = 0xFFFFFFFF;

inline uint32_t packBgr(const uint8_t* pixel) {
    return (uint32_t(pixel[2]) << 16) | (uint32_t(pixel[1]) << 8) | pixel[0];
}

inline bool colorsNear(uint32_t a, uint32_t b, int tolerance) {
    // 未描画の白との誤一致を防ぐ
    if (a == UNDRAWN || b == UNDRAWN) return false;
    for (int shift : {0, 8, 16}) {
        if (std::abs(int((a >> shift) & 255) - int((b >> shift) & 255)) > tolerance)
            return false;
    }
    return true;
}

static const char LOWER_BLOCK[] = "\xe2\x96\x84"; // UTF-8 for ▄（前景色=下、背景色=上）

inline int channelOf(uint32_t color, int k) { return (color >> (8 * k)) & 255; }

inline void appendSgr(std::string& out, uint32_t fg, bool set_fg, uint32_t bg, bool set_bg) {
    const int fr = fg >> 16 & 255, fg_g = fg >> 8 & 255, fb = fg & 255;
    const int br = bg >> 16 & 255, bg_g = bg >> 8 & 255, bb = bg & 255;
    if (set_fg && set_bg) appendFgBg(out, fr, fg_g, fb, br, bg_g, bb);
    else if (set_fg) appendFg(out, fr, fg_g, fb);
    else if (set_bg) appendBg(out, br, bg_g, bb);
}

// 許容差の場所ごとの配分。なめらかな面の誤差は段差や横筋として目立ち、細かい模様の中の
// 誤差は目立たないため、周囲の細かさに応じて許容差を配分する。
constexpr double SMOOTH_TOLERANCE_SCALE = 0.3;  // なめらかな面での倍率
constexpr double TEXTURE_TOLERANCE_SCALE = 1.0; // 細かい模様での倍率
constexpr double TEXTURE_REFERENCE = 16.0;      // 倍率1になる細かさ（隣接画素の明度差の平均）

// 周囲の細かさ（縦横の隣接画素との明度差を近傍で平均した値）を画素ごとに求める
void computeTexture(const cv::Mat& frame, cv::Mat& texture) {
    cv::Mat gray, dx = cv::Mat::zeros(frame.size(), CV_8U), dy = cv::Mat::zeros(frame.size(), CV_8U);
    cv::cvtColor(frame, gray, cv::COLOR_BGR2GRAY);
    if (gray.cols > 1)
        cv::absdiff(gray.colRange(1, gray.cols), gray.colRange(0, gray.cols - 1), dx.colRange(0, gray.cols - 1));
    if (gray.rows > 1)
        cv::absdiff(gray.rowRange(1, gray.rows), gray.rowRange(0, gray.rows - 1), dy.rowRange(0, gray.rows - 1));
    cv::add(dx, dy, texture);
    cv::blur(texture, texture, cv::Size(15, 9));
}

using ToleranceTable = std::array<uint8_t, 256>; // 細かさ → セルの許容差

ToleranceTable makeToleranceTable(int tolerance, bool by_texture) {
    ToleranceTable table;
    for (int i = 0; i < 256; ++i) {
        const double scale = by_texture ? std::clamp(i / TEXTURE_REFERENCE, SMOOTH_TOLERANCE_SCALE,
                                                     TEXTURE_TOLERANCE_SCALE) : 1.0;
        const int value = static_cast<int>(tolerance * scale + 0.5);
        table[i] = static_cast<uint8_t>(tolerance == 0 ? 0 : std::clamp(value, 1, 255));
    }
    return table;
}

// 1行分の変換。行ごとに独立（SGR状態は行頭で不明扱い）なので並列に実行できる。
class RowEncoder {
public:
    // textureが空なら全セルに一様な許容差を使う
    void encode(const cv::Mat& frame, int row, CellColor* screen, std::string& out,
                const cv::Mat& texture, const ToleranceTable& table) {
        out.clear();
        const int cols = frame.cols;
        top_.resize(cols); bottom_.resize(cols); changed_.resize(cols); tolerance_.resize(cols);
        const uint8_t* detail = texture.empty() ? nullptr : texture.ptr<uint8_t>(2 * row);
        const uint8_t* top = frame.ptr<uint8_t>(2 * row);
        const uint8_t* bottom = 2 * row + 1 < frame.rows ? frame.ptr<uint8_t>(2 * row + 1) : nullptr;
        for (int c = 0; c < cols; ++c) {
            top_[c] = packBgr(top + c * 3);
            bottom_[c] = bottom ? packBgr(bottom + c * 3) : 0;
            tolerance_[c] = table[detail ? detail[c] : 0];
            changed_[c] = !(colorsNear(screen[c].fg, top_[c], tolerance_[c]) &&
                            colorsNear(screen[c].bg, bottom_[c], tolerance_[c]));
        }
        uint32_t sgr_fg = UNDRAWN, sgr_bg = UNDRAWN;
        int cursor_col = -1;
        for (int c = 0; c < cols; ++c) {
            if (!changed_[c]) continue; // screenは更新せず、画面の色と比較し続ける
            const uint32_t fg = top_[c], bg = bottom_[c];
            const int tolerance = tolerance_[c];
            if (cursor_col < 0) {
                appendCursorMove(out, row + 1, c + 1);
            } else if (c > cursor_col) {
                out.append("\033[");
                if (c - cursor_col > 1) appendNumber(out, c - cursor_col);
                out.push_back('C');
            }
            cursor_col = c + 1;
            const bool bg_reusable = colorsNear(sgr_bg, bg, tolerance);
            if (fg == bg || (bg_reusable && colorsNear(sgr_bg, fg, tolerance))) {
                if (!bg_reusable) {
                    sgr_bg = pickColor(c, bottom_, false);
                    // 平均色へ寄せても上下同色なので両方が許容差内に収まる
                    appendSgr(out, 0, false, sgr_bg, true);
                }
                out.push_back(' '); // スペースでは前景色のSGR状態を変えない
                screen[c] = {sgr_bg, sgr_bg};
                continue;
            }
            const bool fg_reusable = colorsNear(sgr_fg, fg, tolerance);
            if (!(fg_reusable && bg_reusable) && colorsNear(sgr_fg, bg, tolerance) &&
                colorsNear(sgr_bg, fg, tolerance)) {
                out.append(LOWER_BLOCK, 3); // 上下が入れ替わっただけなら色指定は不要
                screen[c] = {sgr_bg, sgr_fg};
                continue;
            }
            if (!fg_reusable) sgr_fg = pickColor(c, top_, true);
            if (!bg_reusable) sgr_bg = pickColor(c, bottom_, false);
            appendSgr(out, sgr_fg, !fg_reusable, sgr_bg, !bg_reusable);
            out.append(HALF_BLOCK, 3);
            screen[c] = {sgr_fg, sgr_bg}; // 目標色ではなく実際に出した色を記録する
        }
    }

private:
    static constexpr int LOOKAHEAD = 48;

    // cから先のセルを、許容差を守ったまま最も長く1色で塗れる色（区間の平均）を選ぶ
    uint32_t pickColor(int c, const std::vector<uint32_t>& colors, bool is_fg) const {
        if (tolerance_[c] == 0) return colors[c];
        int low[3] = {0, 0, 0}, high[3] = {255, 255, 255}, sum[3] = {0, 0, 0}, count = 0;
        const int end = std::min(static_cast<int>(colors.size()), c + LOOKAHEAD);
        for (int j = c; j < end; ++j) {
            // 描かないセルと、前景色を使わないスペースは制約にならない
            if (!changed_[j] || (is_fg && top_[j] == bottom_[j])) continue;
            int new_low[3], new_high[3];
            bool fits = true;
            for (int k = 0; k < 3; ++k) {
                const int value = channelOf(colors[j], k);
                new_low[k] = std::max(low[k], value - tolerance_[j]);
                new_high[k] = std::min(high[k], value + tolerance_[j]);
                fits = fits && new_low[k] <= new_high[k];
            }
            if (!fits) break;
            for (int k = 0; k < 3; ++k) {
                low[k] = new_low[k];
                high[k] = new_high[k];
                sum[k] += channelOf(colors[j], k);
            }
            ++count;
        }
        uint32_t color = 0;
        for (int k = 0; k < 3; ++k)
            color |= static_cast<uint32_t>(std::clamp((sum[k] + count / 2) / count, low[k], high[k])) << (8 * k);
        return color;
    }

    std::vector<uint32_t> top_, bottom_;
    std::vector<uint8_t> changed_, tolerance_;
};

// 画面との差分を生成する。screenには実際に出した色を記録するため、
// 目標色との誤差は常にそのセルの許容差以内に収まる。
// texture（computeTextureの結果）を渡すと、許容差を場所ごとに配分する。
// 戻り値は出力バイト数。limit を超えたら中断し、全行を処理した場合の推定値（必ずlimit超）を返す
// （screenは途中まで更新済みなので呼び出し側で戻す）。
size_t encodeCellDiff(const cv::Mat& frame, std::vector<CellColor>& screen,
                      std::string& out, int tolerance, size_t limit = SIZE_MAX,
                      const cv::Mat& texture = cv::Mat()) {
    static thread_local std::vector<std::string> row_outputs; // 行バッファはフレーム間で再利用
    out.clear();
    const int rows = (frame.rows + 1) / 2;
    const size_t cells = static_cast<size_t>(frame.cols) * rows;
    if (screen.size() != cells) screen.assign(cells, {UNDRAWN, UNDRAWN});
    if (row_outputs.size() < static_cast<size_t>(rows)) row_outputs.resize(rows);
    std::vector<std::string>& outputs = row_outputs;
    const ToleranceTable table = makeToleranceTable(tolerance, !texture.empty());
    std::atomic<size_t> total{0};
    std::atomic<int> rows_done{0};
    // デコーダと端末の分のコアを残す
    const int threads = std::clamp(omp_get_num_procs() / 3, 1, 6);
    #pragma omp parallel num_threads(threads) if (cells > 20000)
    {
        static thread_local RowEncoder encoder;
        // 行を交互に割り当て、中断時の推定が画面の一部に偏らないようにする
        #pragma omp for schedule(static, 1)
        for (int r = 0; r < rows; ++r) {
            if (total.load(std::memory_order_relaxed) > limit) continue;
            encoder.encode(frame, r, &screen[static_cast<size_t>(r) * frame.cols], outputs[r], texture, table);
            total.fetch_add(outputs[r].size(), std::memory_order_relaxed);
            rows_done.fetch_add(1, std::memory_order_relaxed);
        }
    }
    const size_t bytes = total.load();
    if (bytes > limit) return bytes * rows / rows_done.load(); // rows >= rows_done なので必ずlimit超
    out.reserve(bytes);
    for (int r = 0; r < rows; ++r) out.append(outputs[r]);
    return bytes;
}

// 端末の実測速度から1フレームで送れる量を決め、その範囲で最も小さい許容差（=高画質）を選ぶ。
// 超えるフレームだけ許容差を上げ、余裕があれば1段ずつ元の色へ近づける。
// 粗く描いたセルは、次に低い許容差で比較したとき自然に描き直される。
class AdaptiveEncoder {
public:
    explicit AdaptiveEncoder(double frame_ms) : frame_ms_(frame_ms) {
        levels_.push_back(COLOR_TOLERANCE);
        for (int t : {1, 2, 3, 4, 5, 6, 7, 8, 10, 12, 14, 16, 18, 20, 25, 30, 40})
            if (t > COLOR_TOLERANCE && t < MAX_COLOR_TOLERANCE) levels_.push_back(t);
        if (MAX_COLOR_TOLERANCE > COLOR_TOLERANCE) levels_.push_back(MAX_COLOR_TOLERANCE);
    }

    void encode(const cv::Mat& frame, std::vector<CellColor>& screen, std::string& out) {
        const size_t limit = budget();
        const size_t start = level_;
        backup_ = screen;
        bool texture_ready = false;
        for (;;) {
            if (!texture_ready && levels_[level_] > 0) {
                computeTexture(frame, texture_);
                texture_ready = true;
            }
            const bool last = level_ + 1 == levels_.size();
            const size_t bytes = encodeCellDiff(frame, screen, out, levels_[level_],
                                                last ? SIZE_MAX : limit,
                                                levels_[level_] > 0 ? texture_ : cv::Mat());
            if (last || bytes <= limit) break;
            screen = backup_;
            // 大きく超えるほど一気に上げ、試し直しの回数を抑える
            const size_t step = bytes > limit * 3 ? 6 : bytes > limit * 1.5 ? 4 : 1;
            level_ = std::min(level_ + step, levels_.size() - 1);
        }
        used_ = levels_[level_];
        if (level_ > start) {
            hold_ = HOLD_FRAMES; // 上げた直後は維持し、画質の往復と無駄な試行を防ぐ
        } else if (hold_ > 0) {
            --hold_;
        } else if (level_ > 0 && out.size() < limit * 0.75) {
            --level_;
        }
    }

    // 書き込みスレッドから呼ぶ（encode()と並行してよい）。
    // バッファに吸収されただけの短い書き込みは端末の速度を表さないため除く
    void recordWrite(size_t bytes, double ms) {
        if (ms < 2.0) return;
        // 1フレームの時間を超えたら送信時間の割合をすぐ下げ、予算近くまで送れている間だけ少しずつ上げる。
        // 小さいフレームは余裕の証拠にならないので上げる判断には使わない
        const double ratio = ratio_.load(std::memory_order_relaxed);
        if (ms > frame_ms_) {
            ratio_.store(std::max(MIN_SEND_TIME_RATIO, ratio - 0.03), std::memory_order_relaxed);
        } else if (bytes > budget() * 0.7) {
            ratio_.store(std::min(MAX_SEND_TIME_RATIO, ratio + 0.002), std::memory_order_relaxed);
        }
        avg_bytes_ += (bytes - avg_bytes_) * 0.1;
        avg_ms_ += (ms - avg_ms_) * 0.1;
        bytes_per_ms_.store(avg_bytes_ / avg_ms_, std::memory_order_relaxed);
    }

    size_t budget() const {
        return static_cast<size_t>(bytes_per_ms_.load(std::memory_order_relaxed) * frame_ms_ * sendTimeRatio());
    }
    double sendTimeRatio() const { return ratio_.load(std::memory_order_relaxed); }
    int tolerance() const { return used_; }

private:
    static constexpr int HOLD_FRAMES = 3;
    double frame_ms_;
    double avg_bytes_ = 1e6, avg_ms_ = 10; // 初期値は100MB/s。書き込みスレッド専用
    std::atomic<double> bytes_per_ms_{1e5};
    std::atomic<double> ratio_{MIN_SEND_TIME_RATIO};
    std::vector<int> levels_;
    size_t level_ = 0;
    int used_ = COLOR_TOLERANCE, hold_ = 0;
    std::vector<CellColor> backup_;
    cv::Mat texture_;
};

bool writeAll(int fd, const char* data, size_t size) {
    while (size > 0) {
        const ssize_t written = write(fd, data, size);
        if (written > 0) {
            data += written;
            size -= static_cast<size_t>(written);
        } else if (written < 0 && errno == EINTR) {
            continue;
        } else if (written < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            struct pollfd pfd{fd, POLLOUT, 0};
            int result;
            do { result = poll(&pfd, 1, -1); } while (result < 0 && errno == EINTR);
            if (result <= 0 || (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))) return false;
        } else {
            return false;
        }
    }
    return true;
}

// -ffast-mathでも外部入力のNaN/Infを確実に判定する
inline bool finiteSeconds(double value) {
    uint64_t bits;
    static_assert(sizeof(bits) == sizeof(value), "double must be 64-bit");
    std::memcpy(&bits, &value, sizeof(bits));
    return (bits & UINT64_C(0x7FF0000000000000)) != UINT64_C(0x7FF0000000000000);
}

// steady時計を基準とし、粗い音声offsetは補正のみに使用する
class MediaClock {
public:
    MediaClock(std::chrono::steady_clock::time_point start, double speed)
        : anchor_(start), speed_(speed) {}

    double update(std::chrono::steady_clock::time_point now, bool audio_playing, double audio_seconds) {
        double current = media_ + std::chrono::duration<double>(now - anchor_).count() * speed_;
        if (audio_playing && finiteSeconds(audio_seconds)) {
            const double diff = audio_seconds - current;
            if (std::abs(diff) > 0.100) {
                const int direction = diff > 0 ? 1 : -1;
                large_count_ = direction == large_direction_ ? large_count_ + 1 : 1;
                large_direction_ = direction;
                if (large_count_ >= 5) {
                    current += diff;
                    large_count_ = 0;
                }
            } else {
                large_count_ = 0;
                current += diff * 0.05;
            }
        } else {
            large_count_ = 0;
        }
        media_ = std::max(media_, current); // 音声補正でもメディア時刻は逆行させない
        anchor_ = now;
        return media_;
    }

    std::chrono::steady_clock::time_point timeFor(double media_seconds) const {
        return anchor_ + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
            std::chrono::duration<double>((media_seconds - media_) / speed_));
    }

private:
    std::chrono::steady_clock::time_point anchor_;
    double speed_, media_ = 0;
    int large_count_ = 0, large_direction_ = 0;
};

// 絶対パスとstatの整数値を保存し、mtimeのナノ秒精度を失わない。
bool sourceSignature(const std::string& source, std::string& signature) {
    struct stat st{};
    if (stat(source.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) return false;
    signature = fmt::format("{}\n{}\n{}.{:09}\n", source, st.st_size,
                            st.st_mtim.tv_sec, st.st_mtim.tv_nsec);
    return true;
}

bool regularFile(const char* path) {
    struct stat st{};
    return stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

bool extractAudio(const std::string& source, const char* destination) {
    // fork前に引数を用意し、子ではasync-signal-safeな操作だけを行う。
    const char* args[] = {"ffmpeg", "-nostdin", "-y", "-loglevel", "error",
                          "-i", source.c_str(), "-map", "0:a:0", "-vn",
                          destination, nullptr};
    const pid_t child = fork();
    if (child < 0) return false;
    if (child == 0) {
        const int input = open("/dev/null", O_RDONLY);
        if (input < 0 || dup2(input, STDIN_FILENO) < 0) _exit(126);
        if (input != STDIN_FILENO) close(input);
        execvp(args[0], const_cast<char* const*>(args));
        _exit(127);
    }
    int status = 0;
    pid_t result;
    do { result = waitpid(child, &status, 0); } while (result < 0 && errno == EINTR);
    return result == child && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

// falseなら呼び出し側は古いoutput.wavを開いてはいけない。
bool prepareAudio(const std::string& source) {
    std::string signature;
    if (!sourceSignature(source, signature)) {
        fmt::print(stderr, "[WARNING] Cannot stat audio source; continuing silently.\n");
        return false;
    }
    std::ifstream record("output_wav_source.txt", std::ios::binary);
    const std::string cached((std::istreambuf_iterator<char>(record)), {});
    if (record && cached == signature && regularFile("output.wav")) return true;

    // WAVの置換後に古い記録が残らないよう、先に無効化する。
    if (unlink("output_wav_source.txt") != 0 && errno != ENOENT) {
        fmt::print(stderr, "[WARNING] Cannot invalidate audio cache; continuing silently.\n");
        return false;
    }
    char temporary[] = "output.XXXXXX.wav";
    const int fd = mkstemps(temporary, 4);
    if (fd < 0) {
        fmt::print(stderr, "[WARNING] Cannot create temporary WAV; continuing silently.\n");
        return false;
    }
    close(fd);
    std::string current_signature;
    if (!extractAudio(source, temporary) || !regularFile(temporary) ||
        !sourceSignature(source, current_signature) || current_signature != signature ||
        rename(temporary, "output.wav") != 0) {
        unlink(temporary);
        fmt::print(stderr, "[WARNING] Audio extraction failed or source changed (possibly no audio); continuing silently.\n");
        return false;
    }
    // 記録はWAVのrename成功後にだけ書く。書けなければ次回は再抽出。
    bool recorded = false;
    {
        std::ofstream output("output_wav_source.txt", std::ios::binary | std::ios::trunc);
        output << signature;
        output.close();
        recorded = bool(output);
    }
    if (!recorded) {
        unlink("output_wav_source.txt");
        fmt::print(stderr, "[WARNING] Cannot record audio cache source; next run will extract again.\n");
    }
    return true;
}

// read直後のPOS_MSECを先頭基準にする。不正・停滞・逆行は直近の間隔で補完。
class FrameTimeline {
public:
    explicit FrameTimeline(double fps) : step_(1.0 / fps) {}
    double next(double milliseconds) {
        const double raw = milliseconds / 1000.0;
        const bool valid = finiteSeconds(raw) && raw >= 0;
        if (first_) {
            first_ = false;
            origin_ = valid ? raw : 0;
            return previous_ = 0;
        }
        const double normalized = raw - origin_;
        if (valid && finiteSeconds(normalized) && normalized > previous_) {
            intervals_[interval_count_++ % intervals_.size()] = normalized - previous_;
            previous_ = normalized;
        } else {
            previous_ += fallbackStep();
        }
        return previous_;
    }
private:
    // OpenCVは終端でデコーダに残ったフレームの時刻を0で返す。可変fpsでは平均fpsと
    // 実間隔が大きく違うため、直近の実間隔の中央値で補う（単発の長い静止に影響されない）。
    double fallbackStep() const {
        if (interval_count_ < intervals_.size()) return step_;
        auto sorted = intervals_;
        std::nth_element(sorted.begin(), sorted.begin() + sorted.size() / 2, sorted.end());
        return sorted[sorted.size() / 2];
    }
    double step_, origin_ = 0, previous_ = 0;
    std::array<double, 9> intervals_{};
    size_t interval_count_ = 0;
    bool first_ = true;
};

int main(int argc, char* argv[]) {
    std::signal(SIGPIPE, SIG_IGN); // 閉じたパイプもwriteAllのエラーとして扱う
    for (int signal_number : {SIGINT, SIGTERM, SIGHUP}) std::signal(signal_number, handleStopSignal);
    // stdoutがパイプの場合のみバッファ容量を増やす (TTY接続時はエラーを無視)
    fcntl(STDOUT_FILENO, F_SETPIPE_SZ, 1048576);

    std::error_code path_error;
    const auto source_path = std::filesystem::absolute(argc > 1 ? argv[1] : FILENAME, path_error);
    if (path_error) {
        fmt::print(stderr, "Error: Could not resolve video path: {}\n", path_error.message());
        return 1;
    }
    const std::string source = source_path.string();
    cv::VideoCapture vidObj;
    cv::Mat first_frame;
    double first_msec = 0;
    try {
        if (!vidObj.open(source)) {
            fmt::print(stderr, "Error: Could not open file: {}\n", source);
            return 1;
        }
        const bool read = vidObj.read(first_frame);
        first_msec = vidObj.get(cv::CAP_PROP_POS_MSEC);
        if (!read || first_frame.empty()) {
            fmt::print(stderr, "Error: Could not read first video frame: {}\n", source);
            return 1;
        }
    } catch (const cv::Exception& error) {
        fmt::print(stderr, "Error: Could not decode video: {}\n", error.what());
        return 1;
    }
    std::ios_base::sync_with_stdio(false);
    std::cin.tie(nullptr);

    // ターミナルサイズに合わせた解像度を計算
    const int term_h = std::max(1, getTermHeight() - 1);  // 最終行を使わない（スクロール防止）
    const int term_w = getTermWidth();
    
    // 右端の描画破綻を避けるため、1カラム分の安全マージンを確保
    const int safe_term_w = std::max(1, term_w - 1);
    // 描画幅上限を適用（ターミナル幅との小さい方）
    const int effective_w = std::min(safe_term_w, MAX_RENDER_WIDTH);
    
    // 回転メタデータ適用後のデコード画像を基準にし、整数変換前に上限を適用。
    const double cell_aspect = double(first_frame.cols) / first_frame.rows * FONT_CORRECTION;
    const int target_w = std::clamp(static_cast<int>(std::min(double(effective_w),
                                                            cell_aspect * term_h)), 1, effective_w);
    const int render_rows = std::clamp(static_cast<int>(std::min(double(term_h),
                                                               target_w / cell_aspect)), 1, term_h);
    const int target_h = render_rows * 2;

    fmt::print(stderr, "Terminal: {}x{}, Render: {}x{} (display: {}x{})\n",
               term_w, term_h + 1, target_w, target_h, target_w, (target_h + 1) / 2);
    
    const int display_rows_count = (target_h + 1) / 2;
    SpscRing<TimedFrame> frame_ring(FRAME_RING_CAPACITY);
    frame_ring.init_all([&](TimedFrame& frame) { frame.image.create(target_h, target_w, CV_8UC3); });
    FILE* fp = fopen("output.txt", "w");
    if (!fp) {
        fmt::print(stderr, "Error opening log file\n");
        return -1;
    }
    std::unique_ptr<sf::Music> music;
    if (prepareAudio(source)) {
        music = std::make_unique<sf::Music>();
        if (!music || !music->openFromFile("output.wav")) {
            fmt::print(stderr, "[WARNING] Cannot open extracted audio; continuing silently.\n");
            music.reset();
        } else {
            music->setPitch(speed);
            music->setVolume(volume);
        }
    }
    double fps = vidObj.get(cv::CAP_PROP_FPS);
    if (!finiteSeconds(fps) || fps <= 0) fps = 30;
    const double frame_count = vidObj.get(cv::CAP_PROP_FRAME_COUNT);
    fmt::print(fp, "[CONFIG] term={}x{} render={}x{} display_rows={} fps={:.1f}\n",
               term_w, term_h + 1, target_w, target_h, display_rows_count, fps);

    // 音声の準備中に止められたら、画面を操作する前に終わる
    if (received_signal != 0) {
        fclose(fp);
        return 128 + received_signal;
    }

    std::atomic<bool> producer_done{false};
    std::thread cv_thred([&]() {
        cv::Mat image;
        std::swap(image, first_frame); // 寸法確認に使った先頭フレームも必ず投入する。
        TimedFrame output;
        output.image.create(target_h, target_w, CV_8UC3);
        FrameTimeline timeline(fps);
        double raw_msec = first_msec;
        size_t index = 0;
        try {
            while (!stop_requested.load(std::memory_order_acquire)) {
                output.pts = timeline.next(raw_msec);
                output.index = index++;
                resize(image, output.image, target_h, target_w);
                while (!frame_ring.try_push(output)) {
                    if (stop_requested.load(std::memory_order_acquire)) break;
                    std::this_thread::sleep_for(std::chrono::microseconds(200));
                }
                if (stop_requested.load(std::memory_order_acquire)) break;
                const bool read = vidObj.read(image);
                raw_msec = vidObj.get(cv::CAP_PROP_POS_MSEC);
                if (!read || image.empty()) break;
            }
        } catch (const cv::Exception& error) {
            fmt::print(stderr, "[WARNING] Video decoding stopped: {}\n", error.what());
        }
        vidObj.release();
        producer_done.store(true, std::memory_order_release);
    });

    if (sleep_value > 0) {
        const size_t prebuffer = static_cast<size_t>(std::max(0.0, std::min(
            {120.0, frame_count / sleep_value, double(FRAME_RING_CAPACITY - 1)})));
        while (frame_ring.size_approx() < prebuffer && !producer_done.load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
    // カーソル非表示・画面クリア・自動折り返し無効
    const std::string setup = fmt::format("\033[0m\033[2J\033[H\033[?25l\033[1;{}r\033[?7l", display_rows_count);
    raw_output.enable();
    if (!writeAll(STDOUT_FILENO, setup.data(), setup.size())) stop_requested.store(true);
    const auto start_time = std::chrono::steady_clock::now();
    if (music) music->play();

    // 変換と書き込みを別スレッドに分け、端末が書き込みを受けている間に次を変換する。
    // 差分は直前に変換したフレームが基準なので、変換後のパケットは捨てずに必ず順番に書く。
    // コマ落ちの判断は変換前だけで行う。
    SpscRing<EncodedFrame> packet_ring(2); // 待機は1枚まで（溜めると遅れの判断が古くなる）
    std::atomic<bool> encoder_done{false};
    AdaptiveEncoder encoder(1000.0 / (fps * speed));
    MediaClock clock(start_time, speed);
    std::mutex clock_mutex; // clockとmusicの参照を2スレッドで共有する
    const auto updateClock = [&]() {
        std::lock_guard<std::mutex> lock(clock_mutex);
        return clock.update(std::chrono::steady_clock::now(),
                            music && music->getStatus() == sf::Music::Playing,
                            music ? music->getPlayingOffset().asSeconds() : 0);
    };

    std::thread encode_thread([&]() {
        TimedFrame cur_frame, next_frame;
        cur_frame.image.create(target_h, target_w, CV_8UC3);
        next_frame.image.create(target_h, target_w, CV_8UC3);
        bool pending = false;
        std::vector<CellColor> screen(static_cast<size_t>(target_w) * display_rows_count,
                                      {UNDRAWN, UNDRAWN});
        std::string patch;
        EncodedFrame output;
        size_t dropped = 0;
        int last_height = term_h + 1, last_width = term_w;
        while (!stop_requested.load(std::memory_order_acquire)) {
            if (pending) {
                std::swap(cur_frame, next_frame);
                pending = false;
            } else if (!frame_ring.try_pop(cur_frame)) {
                // doneの公開後、最後のpushを必ず再確認する
                if (producer_done.load(std::memory_order_acquire)) {
                    if (!frame_ring.try_pop(cur_frame)) break;
                } else {
                    std::this_thread::sleep_for(std::chrono::microseconds(200));
                    continue;
                }
            }
            const double media_now = updateClock();
            // 先頭を必ず表示する。次の提示時刻が到来済みの場合だけ現在を破棄。
            while (cur_frame.index != 0 && cur_frame.pts < media_now && frame_ring.try_pop(next_frame)) {
                if (next_frame.pts > media_now) {
                    pending = true;
                    break;
                }
                std::swap(cur_frame, next_frame);
                ++dropped;
            }
            const int height = getTermHeight(), width = getTermWidth();
            const bool resized = height != last_height || width != last_width;
            if (resized) {
                std::fill(screen.begin(), screen.end(), CellColor{UNDRAWN, UNDRAWN});
                last_height = height;
                last_width = width;
            }
            const auto encode_start = std::chrono::steady_clock::now();
            output.budget = encoder.budget();
            encoder.encode(cur_frame.image, screen, patch);
            output.packet.clear();
            if (!patch.empty() || resized) {
                output.packet.append("\033[?2026h");
                if (resized) output.packet.append("\033[0m\033[2J");
                output.packet.append(patch);
                output.packet.append("\033[?2026l");
            }
            output.encode_ms = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - encode_start).count();
            output.pts = cur_frame.pts;
            output.index = cur_frame.index;
            output.patch_bytes = patch.size();
            output.dropped = dropped;
            output.tolerance = encoder.tolerance();
            while (!packet_ring.try_push(output)) {
                if (stop_requested.load(std::memory_order_acquire)) break;
                std::this_thread::sleep_for(std::chrono::microseconds(200));
            }
        }
        encoder_done.store(true, std::memory_order_release);
    });

    std::thread display_thread([&]() {
        EncodedFrame frame;
        size_t displayed = 0, total_bytes = 0;
        double total_write_ms = 0, max_write_ms = 0;
        while (!stop_requested.load(std::memory_order_acquire)) {
            if (!packet_ring.try_pop(frame)) {
                if (encoder_done.load(std::memory_order_acquire)) {
                    if (!packet_ring.try_pop(frame)) break;
                } else {
                    std::this_thread::sleep_for(std::chrono::microseconds(200));
                    continue;
                }
            }
            std::chrono::steady_clock::time_point deadline;
            {
                std::lock_guard<std::mutex> lock(clock_mutex);
                deadline = clock.timeFor(frame.pts);
            }
            // 静止時間の長い動画でもすぐ止まれるよう、細かく区切って待つ
            while (!stop_requested.load(std::memory_order_acquire)) {
                const auto now = std::chrono::steady_clock::now();
                if (now >= deadline) break;
                std::this_thread::sleep_until(std::min(deadline, now + std::chrono::milliseconds(50)));
            }
            if (stop_requested.load(std::memory_order_acquire)) break;
            const double display_media = updateClock();
            const auto write_start = std::chrono::steady_clock::now();
            const bool written = writeAll(STDOUT_FILENO, frame.packet.data(), frame.packet.size());
            const double write_ms = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - write_start).count();
            encoder.recordWrite(frame.packet.size(), write_ms);
            ++displayed;
            total_bytes += frame.patch_bytes;
            total_write_ms += write_ms;
            max_write_ms = std::max(max_write_ms, write_ms);
            if (is_debug) fmt::print(fp, "[DISPLAY] frame={} pts={:.6f} media={:.6f} patch_bytes={} write_ms={:.3f} drops={} tol={} budget={} encode_ms={:.3f} ratio={:.3f}\n",
                                     frame.index, frame.pts, display_media, frame.patch_bytes, write_ms, frame.dropped,
                                     frame.tolerance, frame.budget, frame.encode_ms, encoder.sendTimeRatio());
            if (!written) break;
        }
        stop_requested.store(true, std::memory_order_release);
        if (is_debug) fmt::print(fp, "[TOTAL] avg_KB/frame={:.3f} avg_write_ms={:.3f} max_write_ms={:.3f} drops={}\n",
                                 displayed ? double(total_bytes) / displayed / 1024 : 0,
                                 displayed ? total_write_ms / displayed : 0, max_write_ms, frame.dropped);
    });

    display_thread.join();
    encode_thread.join();
    cv_thred.join();
    if (music) music->stop();
    const std::string restore = "\033[?2026l\033[?25h\033[r\033[?7h\033[0m\033[2J\033[H";
    writeAll(STDOUT_FILENO, restore.data(), restore.size());
    raw_output.restore();
    fmt::print(fp, "end\n");
    fclose(fp);
    return received_signal != 0 ? 128 + received_signal : 0;
}
