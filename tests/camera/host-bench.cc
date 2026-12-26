// SPDX-License-Identifier: Apache-2.0
// 模拟镜头、曝光流水线和相位测量，实际运行HAL的梯度打分、探测决策与Android状态机。
#include "AutoFocus.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <deque>
#include <iostream>
#include <iterator>
#include <map>
#include <string_view>

namespace {

constexpr int kLo = 128, kHi = 900;
constexpr int kWidth = 96, kHeight = 64;
int64_t nowNs = 48000000000000LL;
constexpr int kPicture = ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE;
constexpr int kVideo = ANDROID_CONTROL_AF_MODE_CONTINUOUS_VIDEO;
constexpr int kAuto = ANDROID_CONTROL_AF_MODE_AUTO;
constexpr int kStart = ANDROID_CONTROL_AF_TRIGGER_START;
constexpr int kCancel = ANDROID_CONTROL_AF_TRIGGER_CANCEL;
constexpr int kPassive = ANDROID_CONTROL_AF_STATE_PASSIVE_FOCUSED;
constexpr int kLocked = ANDROID_CONTROL_AF_STATE_FOCUSED_LOCKED;
constexpr int kUnfocused = ANDROID_CONTROL_AF_STATE_PASSIVE_UNFOCUSED;

// 模拟的是相位估计器的输出，不能用这些数据推断RAW像素布局或实机标定精度。
constexpr gaokun3::PdLayout kOv = {"ov13b10", 32, nullptr, 0, false, 0, 300};
constexpr gaokun3::PdLayout kSamsung = {"s5k3l6", 64, nullptr, 0, true, 2, 255};

struct Reading {
	double disparity, confidence, detrended, detrendedConfidence, gradient;
};
std::map<double, std::map<int, Reading>> calibration;

Reading reading(int pos, double width)
{
	const auto &curve = std::min_element(calibration.begin(), calibration.end(),
		[width](const auto &a, const auto &b) {
			return std::abs(a.first - width) < std::abs(b.first - width);
		})->second;
	const auto hi = curve.lower_bound(pos);
	if (hi == curve.end())
		return curve.rbegin()->second;
	if (hi == curve.begin() || hi->first == pos)
		return hi->second;
	const auto lo = std::prev(hi);
	const double f = double(pos - lo->first) / (hi->first - lo->first);
	const auto mix = [&](double Reading::*field) {
		return lo->second.*field * (1.0 - f) + hi->second.*field * f;
	};
	return {mix(&Reading::disparity), mix(&Reading::confidence), mix(&Reading::detrended),
		mix(&Reading::detrendedConfidence), mix(&Reading::gradient)};
}

using Luma = std::array<uint8_t, kWidth * kHeight>;

void renderCalibration(Luma &y, int pos)
{
	// 实测分数是各中心矩形的均值。相邻矩形的总能量差决定两者之间的梯度。
	// 只在一半像素上加脉冲，每个脉冲贡献四条边，灰度整数之间用误差扩散。
	y.fill(128);
	double prevArea = 0, prevTotal = 0;
	for (const auto &entry : calibration) {
		const double width = entry.first;
		const double area = width * width;
		const double total = area * reading(pos, width).gradient;
		const double energy = std::max(0.0, (total - prevTotal) / (area - prevArea));
		const double squared = energy * 128 * 128 / 20000;
		const int base = static_cast<int>(std::sqrt(squared));
		const double fraction = (squared - base * base) / (2 * base + 1);
		double carry = 0;
		for (int j = 0; j < kHeight; ++j) {
			for (int i = j % 2; i < kWidth; i += 2) {
				const double r = std::max(std::abs((2.0 * i + 1) / kWidth - 1),
							  std::abs((2.0 * j + 1) / kHeight - 1));
				if (r > width || r * r <= prevArea)
					continue;
				carry += fraction;
				const int a = base + static_cast<int>(carry);
				carry -= static_cast<int>(carry);
				y[j * kWidth + i] += (i + j) % 4 ? a : -a;
			}
		}
		prevArea = area;
		prevTotal = total;
	}
}

enum class Texture { Text, Flat, Weak, Shoulder };

struct Scene {
	int left, right;
	int bias = 0;
	double confidence = 0.94;
	Texture texture = Texture::Text;
	bool centered = false; // 主体在中央时left是主体峰值，right是四周背景峰值。
	int luma = 128;

	int target(float x0, float x1) const
	{
		const float x = (x0 + x1) / 2;
		const bool foreground = centered ? std::abs(x - 0.5f) < 0.22f : x <= 0.5f;
		return foreground ? left : right;
	}

	double contrast(int pos, int focus) const
	{
		if (texture == Texture::Flat)
			return 1.0;
		// OV实机某次扫描相位零点在330附近，锐度在260附近最高，330仍有约一半。
		// 用双峰近似这类相位与对比度指向不同景深的画面，非逐帧实测数据。
		if (texture == Texture::Shoulder) {
			const double a = (pos - focus) / 29.0, b = (pos - focus - bias) / 96.0;
			return 1.0 + 3.8 * std::exp(-a * a) + 2.0 * std::exp(-b * b);
		}
		const double x = (pos - focus) / 70.0;
		return 1.0 + (texture == Texture::Weak ? 0.30 : 4.3) * std::exp(-x * x);
	}
};

struct Image {
	int pos;
	Scene scene;
};

} // namespace

int af_host_gettime(clockid_t id, timespec *ts)
{
	assert(id == CLOCK_MONOTONIC);
	ts->tv_sec = nowNs / 1000000000;
	ts->tv_nsec = nowNs % 1000000000;
	return 0;
}

namespace gaokun3 {

bool Lens::open(bool center)
{
	fd_ = 1;
	pos_ = center ? 511 : 0;
	return true;
}

bool Lens::setPosition(int pos)
{
	assert(pos >= kLo && pos <= kHi);
	pos_ = pos;
	return true;
}

PhaseResult measurePhase(const RawFrame &raw, const PdLayout &layout,
			 float x0, float, float x1, float)
{
	const auto &image = *reinterpret_cast<const Image *>(raw.data);
	if (!calibration.empty()) {
		const auto r = reading(image.pos, x1 - x0);
		if (layout.detrendBlocks)
			return {true, r.detrended, r.detrendedConfidence};
		return {true, r.disparity, r.confidence};
	}
	const Scene &s = image.scene;
	const int offset = image.pos - s.target(x0, x1) - s.bias;
	const double scale = s.texture == Texture::Shoulder ? (offset < 0 ? 530.0 : 440.0)
							   : (offset < 0 ? 650.0 : 300.0);
	const double d = std::string_view(layout.model) == kOv.model
			 ? std::clamp(offset / scale, -0.50, 0.75) : offset / 255.0;
	return {true, d, s.texture == Texture::Flat ? 0.05 : s.confidence};
}

} // namespace gaokun3

namespace {

struct Camera {
	gaokun3::Lens lens;
	gaokun3::AutoFocus af;
	const gaokun3::PdLayout *layout;
	const int delay;
	bool dark;
	Scene scene;
	std::deque<Image> images;
	std::deque<std::array<float, 4>> windows;
	std::array<float, 4> view{0, 0, 1, 1};
	const int fps;
	int frames = 0, moves = 0, travel = 0, lastMove = 0;
	int missingRaw = 0;
	int mode = kPicture;
	bool right = false;
	int movingLens = -1;

	Camera(const gaokun3::PdLayout *pd, int lag, int start, Scene initial, bool lowLight = false)
		: layout(pd), delay(lag), dark(lowLight), scene(initial),
		  images(lag, {start, initial}), windows(4, {0.15f, 0.15f, 0.85f, 0.85f}),
		  fps(dark ? 15 : (pd || lag == 1 || !calibration.empty() ? 30 : 60))
	{
		lens.open();
		lens.setPosition(start);
		af.attach(&lens);
		af.setPhaseLayout(layout);
		af.setMode(mode);
	}

	void frame(bool stable = true)
	{
		const int64_t period = 1000000000 / fps;
		nowNs += period;
		af.setMode(mode);
		const int before = lens.position();
		// 长行程时马达跟不上逐帧改写的目标码值，队列应记录实际位置。
		if (movingLens >= 0) {
			const int step = 2500 / fps;
			movingLens += std::clamp(before - movingLens, -step, step);
		}
		images.push_back({movingLens >= 0 ? movingLens : before, scene});
		const Image image = images.front();
		images.pop_front();
		const int pos = image.pos;
		// AfWindows按请求排队。高增益时FocusFoM还在使用先前的窗口。
		std::array<float, 4> region;
		af.region(region.data());
		windows.push_back(region);
		const auto window = windows.front();
		const int focus = image.scene.target(window[0], window[2]);
		windows.pop_front();
		const double fom = 100 * image.scene.contrast(pos, focus);
		const auto amplitude = [&](int depth) {
			return static_cast<int>(std::lround(image.scene.luma * 0.25 *
				std::sqrt(image.scene.contrast(pos, depth))));
		};
		const int left = amplitude(image.scene.left), rightSide = amplitude(image.scene.right);
		Luma y{};
		for (int j = 0; j < kHeight; ++j) {
			for (int i = 0; i < kWidth; ++i) {
				const bool foreground = image.scene.centered ?
					std::abs(2 * i + 1 - kWidth) < 0.44 * kWidth &&
					std::abs(2 * j + 1 - kHeight) < 0.44 * kHeight : i < kWidth / 2;
				const int a = foreground ? left : rightSide;
				y[j * kWidth + i] = image.scene.luma + ((i + j) % 2 ? a : -a);
			}
		}
		if (!calibration.empty())
			renderCalibration(y, pos);
		const gaokun3::RawFrame raw{reinterpret_cast<const uint8_t *>(&image), 0, 4208, 3120};
#ifdef AF_HAS_SENSOR_TIME
		// 设置首行曝光时刻，使镜头稳定点（假定12ms）位于两帧正中，前delay帧属于旧位置。
		const int64_t exposure = dark ? 60000000 : delay == 1 ? 10000000 : layout ? 30000000 : 15000000;
		const int64_t sensor = nowNs - delay * period - period / 2 + 12000000 + exposure;
#else
		const int64_t sensor = 0, exposure = 0;
#endif
		const bool hasRaw = layout && af.wantsRaw(sensor, exposure) && frames >= missingRaw;
		af.onFrame(y.data(), kWidth, kHeight, kWidth, stable, hasRaw ? &raw : nullptr,
			   fom, dark ? 12.0 : 1.5, view.data(), sensor, exposure, window.data());
		++frames;
		const int step = std::abs(lens.position() - before);
		assert(step <= 150);
		if (step) {
			++moves;
			travel += step;
			lastMove = frames;
		}
	}

	void startAuto()
	{
		mode = kAuto;
		af.setMode(mode);
		af.trigger(kStart);
		assert(af.afState() == ANDROID_CONTROL_AF_STATE_ACTIVE_SCAN);
	}

	void manual(int pos)
	{
		mode = ANDROID_CONTROL_AF_MODE_OFF;
		af.setMode(mode);
		af.setManualFocus(10.0f * (pos - kLo) / (kHi - kLo));
		for (int i = 0; i < 12; ++i)
			frame();
		assert(af.afState() == ANDROID_CONTROL_AF_STATE_INACTIVE && lens.position() == pos);
	}

	void resumeContinuous(bool locked)
	{
		if (locked) {
			const int saved = lens.position();
			for (int i = 0; i < 12; ++i) {
				frame();
				assert(af.afState() == kLocked && lens.position() == saved);
			}
			af.trigger(kCancel);
		}
		// 在途画面和重扫防抖期间可能仍报告旧焦点的PASSIVE_FOCUSED。
		for (int i = 0; i < 15 && af.afState() == kPassive; ++i)
			frame();
	}

	int run(const char *name, int expected = kPassive, bool carry = false)
	{
		const int initial = lens.position(), start = frames, writes = moves, distance = travel;
		const int focus = right ? scene.right : scene.left;
		for (int i = 0; i < 160; ++i) {
			frame();
			if (carry && i == 0)
				mode = kAuto;
			const int state = af.afState();
			if (state == kPassive || state == kUnfocused || state == kLocked ||
			    state == ANDROID_CONTROL_AF_STATE_NOT_FOCUSED_LOCKED)
				break;
		}
		const int finalState = af.afState();
		const int lock = frames - start;
		// 最后一次回到峰值之后，交付的图像仍可能是上一次探测位置。
		for (int i = 0; i < 10; ++i)
			frame();
		const int visible = std::max(lock, lastMove + delay + 1 - start);
		const int error = scene.texture == Texture::Flat ? 0 : std::abs(lens.position() - focus);
		const bool ok = finalState == expected && af.afState() == expected &&
				error <= 25 && visible == lock;
		std::printf("%s,%s,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d\n", name,
			    layout ? layout->model : "none", delay, dark, initial, focus, scene.bias,
			    lock, visible, moves - writes, travel - distance, lens.position(), error,
			    finalState, af.afState(), fps, ok);
		if (expected == kLocked) {
			af.trigger(kCancel);
			if (mode == kAuto)
				assert(af.afState() == ANDROID_CONTROL_AF_STATE_INACTIVE);
		}
		return lock;
	}

	void repeatAuto(const char *name)
	{
		// 同一构图再次触发时，首张有效曝光应能直接确认焦点，无需重新驱动马达。
		const int before = moves;
		startAuto();
		const int lock = run(name, kLocked);
		assert(moves == before);
#ifdef AF_HAS_SENSOR_TIME
		assert(lock == delay + 1);
#else
		assert(lock == 5);
#endif
	}
};

void sweep(int lag)
{
	for (int start : {160, 511, 850}) {
		for (int peak = kLo; peak <= kHi; peak += AF_BENCH_STEP) {
			const Scene target{peak, peak};
			Camera ov(&kOv, lag, start, target);
			ov.run("ov");
			ov.repeatAuto("ov_repeat");
			Camera samsung(&kSamsung, lag, start, {peak, peak, -15});
			samsung.run("samsung_bias");
			Camera cdaf(nullptr, lag, start, target);
			cdaf.run("cdaf");
			cdaf.repeatAuto("cdaf_repeat");
			Camera dark(nullptr, lag, start, target, true);
			dark.run("cdaf_fom");
		}
	}
}

void controls(int lag)
{
	for (int initial : {151, 511, 707}) {
		Camera biased(&kOv, lag, initial, {258, 258, 72, 0.98, Texture::Shoulder});
		biased.run("shoulder");
		biased.repeatAuto("shoulder_repeat");
	}
	for (const auto *layout : {&kOv, &kSamsung, static_cast<const gaokun3::PdLayout *>(nullptr)}) {
		Camera flat(layout, lag, 511, {320, 320, 0, 0.10, Texture::Flat});
		flat.run("flat", kUnfocused);
		Camera weak(layout, lag, 511, {320, 320, 0, 0.20, Texture::Weak}, true);
		weak.run("weak");
		Camera fallback(layout, lag, 511, {308, 308, 0, 0.15});
		fallback.run("untrusted");
		Camera missing(layout, lag, 511, {718, 718});
		missing.missingRaw = 200;
		missing.run("raw_missing");
		for (int peak : {kLo, kHi}) {
			Camera edge(layout, lag, 511, {peak, peak});
			edge.startAuto();
			edge.run("limits", kLocked);
		}
		for (bool dark : {false, true}) {
			for (int mode : {kPicture, kVideo}) {
				Camera tap(layout, lag, 511, {280, 620}, dark);
				tap.mode = mode;
				tap.af.setMode(mode);
				tap.af.setRegion(0.1f, 0.3f, 0.4f, 0.7f);
				tap.run("left");
				tap.right = true;
				tap.af.setRegion(0.6f, 0.3f, 0.9f, 0.7f);
				tap.af.trigger(kStart);
				tap.run(mode == kVideo ? "video_tap" : "photo_tap", kLocked, true);
			}
		}
		Camera cut(layout, lag, 511, {320, 320});
		cut.run("warmup");
		cut.af.trigger(kStart);
		assert(cut.af.afState() == kLocked);
		cut.scene = {690, 690};
		cut.resumeContinuous(true);
		cut.run("continuous");
		cut.scene = {320, 320};
		cut.startAuto();
		cut.run("cut", kLocked);
		// 亮度变化期间暂停采样，到位后继续。撤销单次扫描也要停止尚未完成的分步移动。
		cut.scene = {740, 740};
		cut.startAuto();
		for (int i = 0; i < 8; ++i)
			cut.frame(false);
		cut.run("ae_recovery", kLocked);
		cut.scene = {190, 190};
		cut.startAuto();
		for (int i = 0; i < 30 && cut.lens.position() > 700; ++i)
			cut.frame();
		cut.af.trigger(kCancel);
		const int stopped = cut.lens.position();
		for (int i = 0; i < 8; ++i) {
			cut.frame();
			assert(cut.af.afState() == ANDROID_CONTROL_AF_STATE_INACTIVE);
			assert(cut.lens.position() == stopped);
		}
	}
}

void history(int lag)
{
#ifdef AF_HAS_SENSOR_TIME
	Camera travel(nullptr, lag, 260, {260, 260, 0, 0.94, Texture::Shoulder});
	travel.af.setRegion(0.1f, 0.3f, 0.4f, 0.7f);
	travel.run("travel_base");
	travel.manual(707);
	travel.movingLens = 707;
	travel.startAuto();
	travel.run("travel_return", kLocked);
	assert(std::abs(travel.lens.position() - 260) <= 8);
#endif
	for (auto layout : {&kOv, static_cast<const gaokun3::PdLayout *>(nullptr)}) {
		Camera c(layout, lag, 511, {310, 310, 0, 0.94, Texture::Shoulder});
		c.run("history_base");
		c.scene.luma = 88;
		c.startAuto();
		c.run("metering", kLocked);
		auto tap = [&](bool right, const char *name) {
			c.right = right;
			c.af.setRegion(right ? 0.6f : 0.1f, 0.3f, right ? 0.9f : 0.4f, 0.7f);
			c.startAuto();
			c.run(name, kLocked);
		};
		tap(false, "local_peak");
		c.repeatAuto("same_tap");
		c.scene.luma = 128;
		c.scene.right = 710;
		tap(true, "new_depth");
		tap(false, "back_left");
		c.manual(810);
		tap(false, "manual_static");
		// 同样的明暗构图，物距发生变化。返回历史峰值也必须重新验证。
		c.manual(810);
		c.scene.left = 600;
		tap(false, "manual_changed");

		// 在默认窗口中让背景占多数，随后显式点按背景。
		Camera center(layout, lag, 510, {550, 470, 0, 0.94, Texture::Text, true});
		center.run("center_subject");
		center.right = true;
		center.af.setRegion(0.77f, 0.3f, 0.92f, 0.7f);
		center.startAuto();
		center.run("edge_subject", kLocked);

		Camera held(layout, lag, 511, {310, 710});
		held.af.setRegion(0.1f, 0.3f, 0.4f, 0.7f);
		held.run("locked_left");
		held.af.trigger(kStart);
		held.right = true;
		held.af.setRegion(0.6f, 0.3f, 0.9f, 0.7f);
		held.resumeContinuous(true);
		held.run("region_unlock");

		// 搜索途中改变IFE视场和默认区域，前后两种取景的分数不能拼成同一条曲线。
		for (bool dark : {false, true}) {
			Camera zoom(layout, lag, 510, {320, 320}, dark);
			for (int i = 0; i < 16 && !zoom.moves; ++i)
				zoom.frame();
			assert(zoom.moves);
			zoom.view = {0.25f, 0.25f, 0.75f, 0.75f};
			zoom.af.clearRegion(0.25f, 0.25f, 0.75f, 0.75f);
			zoom.scene = {655, 655};
			zoom.run(dark ? "zoom_fom" : "zoom");
			std::array<float, 4> window;
			zoom.af.region(window.data());
			assert(std::abs(window[0] - 0.325f) < 1e-5f && std::abs(window[2] - 0.675f) < 1e-5f);
		}
	}

	// 高增益下使用FocusFoM，降增益后切到亮度梯度。两种分数不能直接比较。
	for (bool locked : {false, true}) {
		Camera c(nullptr, lag, 511, {310, 310}, true);
		c.run("gain_base");
		if (locked)
			c.af.trigger(kStart);
		c.scene = {710, 710};
		c.dark = false;
		c.resumeContinuous(locked);
		c.run(locked ? "gain_unlock" : "gain_change");
		c.startAuto();
		c.run("gain_auto", kLocked);
	}
}

} // namespace

int main(int argc, char **argv)
{
	// 重启后DW9714的缓存控件可能为0，首次采样前应回到有效行程。
	gaokun3::Lens lens;
	lens.open(false);
	gaokun3::AutoFocus af;
	af.attach(&lens);
	assert(lens.position() == kLo);
	std::puts("case,layout,delay,dark,initial,target,bias,frames,visible,moves,travel,final,error,state,held,fps,ok");
	if (argc > 1 && std::string_view(argv[1]) == "--history") {
		for (int lag : {1, 2, 3, 4})
			history(lag);
		return 0;
	}
	int pos;
	double width;
	Reading r{};
	while (std::cin >> pos >> width >> r.disparity >> r.confidence >> r.detrended
			>> r.detrendedConfidence >> r.gradient)
		calibration[width][pos] = r;
	if (!calibration.empty()) {
		for (const auto &point : calibration.begin()->second) {
			const int start = point.first;
			Camera test(&kOv, 2, start, {255, 255});
			test.startAuto();
			test.run("calib", kLocked);
			test.repeatAuto("calib_repeat");
			test.af.setRegion(0.4f, 0.4f, 0.6f, 0.6f);
			test.startAuto();
			test.run("calib_tap", kLocked);
			// 同一全尺寸曲线屏蔽相位输入，以隔离对比度搜索策略的影响。
			Camera cdaf(nullptr, 2, start, {255, 255});
			cdaf.startAuto();
			cdaf.run("calib_cdaf", kLocked);
			cdaf.af.setRegion(0.4f, 0.4f, 0.6f, 0.6f);
			cdaf.startAuto();
			cdaf.run("calib_cdaf_tap", kLocked);
		}
		return 0;
	}
	for (int lag : {1, 2, 3, 4}) {
		sweep(lag);
		controls(lag);
	}
}
