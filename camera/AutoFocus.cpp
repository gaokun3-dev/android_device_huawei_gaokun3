/* SPDX-License-Identifier: Apache-2.0 */
#include "AutoFocus.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <ctime>

#include <sys/system_properties.h>

#include <log/log.h>

namespace gaokun3 {

static int64_t monotonicNs()
{
	timespec ts{};
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

/* CAMIF在第20行中断，减去曝光时长可近似首行曝光的开始时刻。
 * 其他时间基准的时间戳不能和写马达时的CLOCK_MONOTONIC比较。 */
static int64_t exposureStart(int64_t sensorNs, int64_t exposureNs)
{
	if (sensorNs <= exposureNs || exposureNs <= 0)
		return 0;
	const int64_t age = monotonicNs() - sensorNs;
	return age >= 0 && age < 1000000000LL ? sensorNs - exposureNs : 0;
}

void AutoFocus::waitForExposure(int marginMs)
{
	readyNs_ = std::max<int64_t>(readyNs_, monotonicNs() + marginMs * 1000000LL);
	settle_ = kSettleFrames;
}

bool AutoFocus::exposureReady(int64_t sensorNs, int64_t exposureNs)
{
	if (!readyNs_)
		return true;
	if (const int64_t start = exposureStart(sensorNs, exposureNs)) {
		if (start < readyNs_)
			return false;
	} else if (settle_ > 0) {
		--settle_;
		return false;
	}
	readyNs_ = 0;
	settle_ = 0;
	return true;
}

void AutoFocus::forgetFocus()
{
	recentTaps_ = {};
	beginProbing();
}

void AutoFocus::beginProbing()
{
	confirmed_ = {};
	profiles_.clear();
	sampledPeak_ = -1;
}

void AutoFocus::attach(Lens *lens)
{
	std::lock_guard<std::mutex> lk(m_);
	lens_ = lens;
	forgetFocus();
	if (lens_) {
		const int lo = std::max(kLensLow, lens_->minPos());
		const int hi = std::min(kLensHigh, lens_->maxPos());
		if (lo < hi)
			lens_->setPosition(std::clamp(lens_->position(), lo, hi));
		bestPos_ = lens_->position();
	}
}

bool AutoFocus::ready() const
{
	std::lock_guard<std::mutex> lk(m_);
	return lens_ && lens_->usable();
}

bool AutoFocus::shouldScan() const
{
	switch (mode_) {
	case Mode::ContinuousPicture:
	case Mode::ContinuousVideo:
		return true;
	case Mode::Auto:
		return triggered_;
	default:
		return false;
	}
}

void AutoFocus::setMode(uint8_t androidAfMode)
{
	Mode nm = Mode::Off;
	switch (androidAfMode) {
	case ANDROID_CONTROL_AF_MODE_AUTO:
		nm = Mode::Auto;
		break;
	case ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE:
		nm = Mode::ContinuousPicture;
		break;
	case ANDROID_CONTROL_AF_MODE_CONTINUOUS_VIDEO:
		nm = Mode::ContinuousVideo;
		break;
	default:
		nm = Mode::Off;
		break;
	}

	std::lock_guard<std::mutex> lk(m_);
	if (startAge_ < 99)
		startAge_++;
	if (regionAge_ < 99)
		regionAge_++;
	if (nm == mode_)
		return;
	ALOGI("AF 模式 %u -> %d（0=OFF 1=AUTO 2=CONT_PIC 3=CONT_VID）",
	      androidAfMode, static_cast<int>(nm));
	/*
	 * CameraX taps to focus with the region and AF_TRIGGER_START in a request
	 * that still carries the continuous mode, and switches to AUTO in the next
	 * one. Keep that triggered search (or its lock) going in AUTO instead of
	 * dropping it to INACTIVE; only a START from the last kStartCarryRequests
	 * requests, not an old lock.
	 */
	const bool carry = triggered_ && startAge_ <= kStartCarryRequests &&
			   nm == Mode::Auto &&
			   (mode_ == Mode::ContinuousPicture || mode_ == Mode::ContinuousVideo);
	mode_ = nm;
	/* 手动对焦位置仅在本次OFF期间有效；重新进入OFF且未指定距离时不移动镜头 */
	manualPos_ = -1;
	if (carry) {
		ALOGI("AF 带着触发进入 AUTO（%s）", scanning_ ? "继续扫" : "保持锁定");
		return;
	}
	rescanOnUnlock_ = false;
	moveTarget_ = -1;
	returning_ = false;
	triggered_ = false;
	scanning_ = false;
	converged_ = false;
	stable_ = 0;
	refScore_ = -1.0;
	/* 仅连续模式自动开始扫描；AUTO模式按Camera3状态机停留在INACTIVE，等待AF_TRIGGER_START。 */
	if (nm == Mode::ContinuousPicture || nm == Mode::ContinuousVideo)
		startScan();
}

void AutoFocus::trigger(uint8_t androidAfTrigger)
{
	std::lock_guard<std::mutex> lk(m_);
	/*
	 * 遵循CaptureResult各模式AF状态机：
	 * - AUTO：START进入ACTIVE_SCAN并锁定；CANCEL回到INACTIVE。
	 * - CONTINUOUS_PICTURE：START时若正在扫描则扫完后锁定，否则按当前状态立即锁定。
	 * - CONTINUOUS_VIDEO：START立即结束当前扫描并锁定（点选新区域后kStartCarryRequests个
	 *   请求内到达的START除外，需完成该区域扫描后再锁定）。
	 * - 连续模式CANCEL：解锁并恢复连续对焦，保留当前合焦状态。
	 */
	if (mode_ == Mode::Off)
		return;
	if (androidAfTrigger == ANDROID_CONTROL_AF_TRIGGER_START) {
		ALOGI("AF 触发 START（模式 %d，%s）", static_cast<int>(mode_),
		      scanning_ ? "正在扫" : "未在扫");
		triggered_ = true;
		if (mode_ != Mode::Auto)
			startAge_ = 0;
		if (mode_ == Mode::Auto) {
			startScan();
		} else if (scanning_ && mode_ == Mode::ContinuousVideo &&
			   !(regionScan_ && regionAge_ <= kStartCarryRequests)) {
			/* 视频模式立即停在当前最佳位置并锁定；若相位已判合焦（正在对比度精调），仍按合焦处理。 */
			finishScan(pdDonePos_ >= 0);
		}
		/* A tap (a scan started by the app's new region, the START within
		 * kStartCarryRequests requests of it) runs to its end and then
		 * locks, as triggered_ is set. */
		/* 连续拍照：若正在扫描，finishScan()见triggered_置位即锁定；未扫描则直接按converged_锁定。 */
	} else if (androidAfTrigger == ANDROID_CONTROL_AF_TRIGGER_CANCEL) {
		ALOGI("AF 触发 CANCEL");
		triggered_ = false;
		stable_ = 0;
		if (mode_ == Mode::Auto) {
			scanning_ = false;
			returning_ = false;
			converged_ = false;
			moveTarget_ = -1;
		} else if (rescanOnUnlock_) {
			startScan();
			restarted_ = true;
		}
	}
}

/* 调用者必须已持锁。 */
void AutoFocus::startScan()
{
	if (!lens_ || !lens_->usable())
		return;
	scanning_ = true;
	rescanOnUnlock_ = false;
	returning_ = false;
	moveTarget_ = -1;
	converged_ = false;
	moves_ = 0;
	bestScore_ = 0.0;
	bestPos_ = lens_->position();
	stable_ = 0;
	fineDone_ = false;
	samples_.clear();
	phaseMode_ = pdLayout_ != nullptr;
	pdSteps_ = 0;
	pdOff_ = 0;
	pdGain_ = pdLayout_ ? pdLayout_->codesPerUnit : 0.0;
	pdLastPos_ = -1;
	pdConfirm_ = false;
	pdDonePos_ = -1;
	pdAt_.clear();
	restarted_ = false;
	noRaw_ = 0;
	regionScan_ = false;
	origin_ = bestPos_;
	sweep_.clear();
	sweepIdx_ = 0;
	waitForExposure(6);
}

/* 从上一次位置向外扩展。先用小步确认当前位置是否已经在峰顶。
 * 弱纹理、远离焦点的平坦区继续向两端搜，直到峰两侧均回落或到达端点。 */
int AutoFocus::coarseProbe() const
{
	const int lo = std::max(lens_->minPos(), kLensLow);
	const int hi = std::min(lens_->maxPos(), kLensHigh);
	const auto &[left, a] = *samples_.begin();
	const auto &[right, b] = *samples_.rbegin();
	const double cutoff = bestScore_ / kHwMinRise;
	/* 两侧都已离开峰顶，只要峰谷比达标，就不必再向降幅较小的一侧远扫。 */
	if (bestPos_ > left && bestPos_ < right && std::max(a, b) * 1.06 < bestScore_ &&
	    focusable(bestScore_))
		return -1;
	const bool lower = left > lo && (a >= cutoff || bestScore_ < kHwFloor);
	const bool higher = right < hi && (b >= cutoff || bestScore_ < kHwFloor);
	if (!lower && !higher)
		return -1;

	/* 平台上继续当前方向，避免来回跨越整段行程。 */
	bool preferLower = lens_->position() == left ? a >= 0.9 * b : a > 1.1 * b;
	if (left == right) {
		/* 相位步数用尽时仍可借用最后一次可信方向。无相位且靠近远端时向内探测。 */
		const bool directed = pdAt_.count(left) && pdSteps_ >= kPdMaxSteps;
		preferLower = directed ? pdLastD_ > 0.0 : left >= lo + kCoarseStep;
	}
	/* 一个细步内锐度已明显上升时，继续小步以便直接夹住峰，
	 * 平缓的离焦区仍用大步跨过。 */
	auto stepFrom = [&](int pos, double value, int sign) {
		const auto inner = samples_.find(pos - sign * kFineStep);
		if (pos == origin_ || (inner != samples_.end() && value > kHwMinRise * inner->second))
			return kFineStep;
		return kCoarseStep;
	};
	if (lower && (!higher || preferLower))
		return std::max(lo, left - stepFrom(left, a, -1));
	return std::min(hi, right + stepFrom(right, b, 1));
}

bool AutoFocus::apply(int pos)
{
	if (!lens_ || !lens_->setPosition(pos))
		return false;
	justMoved_ = true;
	return true;
}

/* DW9714直接移到指定位置，限制每帧行程以减轻冲击。 */
bool AutoFocus::moveTo(int pos)
{
	const int cur = lens_->position();
	const int step = std::clamp(pos - cur, -kMaxJump, kMaxJump);
	if (!apply(cur + step)) {
		moveTarget_ = -1;
		return false;
	}
	/* 分步指令可快于镜头响应。实测约450码的连续回移在60fps下
	 * 需约180ms，按每段行程累加尚未完成的时间，末步另保留稳定下限。 */
	const int distance = std::abs(step);
	const bool arrived = cur + step == pos;
	if (moveTarget_ >= 0 || !arrived)
		readyNs_ = std::max(readyNs_, monotonicNs()) + distance * 400000LL;
	const int settleMs = arrived && moveTarget_ >= 0 ? 78 : distance > 110 ? 45 : distance > 60 ? 25 : 18;
	waitForExposure(settleMs);
	moveTarget_ = arrived ? -1 : pos;
	return true;
}

/* 调用者必须已持锁。 */
bool AutoFocus::focusable(double best) const
{
	if (samples_.size() < 2)
		return false;
	double lowest = best;
	for (const auto &[pos, score] : samples_)
		lowest = std::min(lowest, score);
	return best >= kHwMinRise * std::max(lowest, kHwFloor);
}

/* 调用者必须已持锁。 */
void AutoFocus::finishScan(bool byPhase)
{
	scanning_ = false;
	converged_ = byPhase || focusable(bestScore_);
	/* 峰值落在采样点之间时，利用最佳点及其±kFineStep邻点拟合抛物线顶点。 */
	const int sampledBest = bestPos_;
	if (samples_.size() >= 2)
		sampledPeak_ = sampledBest;
	const auto l = samples_.find(bestPos_ - kFineStep);
	const auto r = samples_.find(bestPos_ + kFineStep);
	if (converged_ && l != samples_.end() && r != samples_.end()) {
		const double curv = l->second - 2 * bestScore_ + r->second;
		if (curv < 0) {
			const double off = std::clamp(0.5 * (l->second - r->second) / curv, -0.5, 0.5);
			bestPos_ += static_cast<int>(std::lround(off * kFineStep));
		}
	}
	stable_ = 0;
	/* 锁定应对应最佳点曝光的画面，避免按下快门时拍到最后一个探测点。 */
	moveTarget_ = -1;
	returning_ = lens_ && lens_->position() != bestPos_;
	if (returning_ && !moveTo(bestPos_)) {
		returning_ = false;
		converged_ = false;
	}
	refScore_ = -1.0;
	/*
	 * 计算相位重扫基准pdRef_：取最终位置测得的错位，经抛物线微调落于两采样点间（间距
	 * ≤2×kFineStep）时线性插值；无法插值时取最佳采样点读数，若均无读数则禁用本次相位重扫。
	 */
	pdRef_ = 0.0;
	if (byPhase) {
		const auto hi = pdAt_.lower_bound(bestPos_);
		if (hi != pdAt_.end() && hi->first == bestPos_) {
			pdRef_ = hi->second;
		} else if (hi != pdAt_.end() && hi != pdAt_.begin() &&
			   hi->first - std::prev(hi)->first <= 2 * kFineStep) {
			const auto lo = std::prev(hi);
			pdRef_ = lo->second + (hi->second - lo->second) * (bestPos_ - lo->first) /
						      static_cast<double>(hi->first - lo->first);
		} else if (const auto at = pdAt_.find(sampledBest); at != pdAt_.end()) {
			pdRef_ = at->second;
		} else {
			pdRescanOk_ = false;
		}
	}
	ALOGI("AF 搜索结束：最佳位置 %d 分数 %.1f（%s）共 %d 次移动",
	      bestPos_, bestScore_, converged_ ? "已合焦" : "未合焦（场景对比度太低）",
	      moves_);
}

/*
 * 计算AF区域亮度梯度能量：抽样计算相邻像素差的平方和均值，除以亮度均值平方（抑制
 * 曝光与增益影响）后乘1e4，总样本数不超过约kGradSamples。
 */
double AutoFocus::gradientEnergy(const uint8_t *y, int w, int h, int stride, const float region[4],
				 double viewW)
{
	if (w < 4 || h < 4)
		return 0.0;
	/*
	 * 差分步长按全视场等效宽度自适应（IFE变焦时按viewW折算）：高分辨率下1像素差分
	 * 受噪声主导、对失焦不敏感，约按fullW/1000取步长（4208宽取4像素，1952宽取2像素）。
	 */
	const double fullW = w / std::clamp(viewW, 0.05, 1.0);
	const int d = std::max(1, static_cast<int>(std::lround(fullW / 1000.0)));
	if (w < d + 2 || h < d + 2)
		return 0.0;
	const int x0 = std::clamp(static_cast<int>(region[0] * w), 0, w - d - 1);
	const int x1 = std::clamp(static_cast<int>(region[2] * w), x0 + 1, w - d);
	const int y0 = std::clamp(static_cast<int>(region[1] * h), 0, h - d - 1);
	const int y1 = std::clamp(static_cast<int>(region[3] * h), y0 + 1, h - d);
	const double area = static_cast<double>(x1 - x0) * (y1 - y0);
	const int step = std::max(1, static_cast<int>(std::ceil(std::sqrt(area / kGradSamples))));
	uint64_t g = 0, m = 0, n = 0;
	for (int yy = y0; yy < y1; yy += step) {
		const uint8_t *r0 = y + static_cast<size_t>(yy) * stride;
		const uint8_t *r1 = r0 + static_cast<size_t>(d) * stride;
		for (int xx = x0; xx < x1; xx += step) {
			const int dx = r0[xx + d] - r0[xx], dy = r1[xx] - r0[xx];
			g += static_cast<uint64_t>(dx * dx + dy * dy);
			m += r0[xx];
			n++;
		}
	}
	if (!n)
		return 0.0;
	const double mean = static_cast<double>(m) / n;
	return mean < 1.0 ? 0.0 : static_cast<double>(g) / n / (mean * mean) * 1e4;
}

AutoFocus::Grid AutoFocus::spatialStats(const uint8_t *y, int w, int h, int stride, double viewW)
{
	Grid grid{};
	const int d = std::max(1, static_cast<int>(std::lround(w / std::clamp(viewW, 0.05, 1.0) / 1000)));
	if (w <= d || h <= d)
		return grid;
	/* 小窗口仅覆盖几格，须有足够样本区分峰顶与噪声。整幅图共取76800点。 */
	for (int j = 0; j < kRows * kTileSide; ++j) {
		const int row = (2 * j + 1) * (h - d) / (2 * kTileSide * kRows);
		const uint8_t *line = y + static_cast<size_t>(row) * stride;
		for (int i = 0; i < kCols * kTileSide; ++i) {
			const int x = (2 * i + 1) * (w - d) / (2 * kTileSide * kCols);
			const int dx = line[x + d] - line[x], dy = line[x + d * stride] - line[x];
			Tile &cell = grid[j / kTileSide * kCols + i / kTileSide];
			cell.luma += line[x];
			cell.gradient += dx * dx + dy * dy;
		}
	}
	return grid;
}

bool AutoFocus::localPeak(const Grid &now, const float roi[4]) const
{
	const auto a = profiles_.find(sampledPeak_ - kFineStep);
	const auto b = profiles_.find(sampledPeak_);
	const auto c = profiles_.find(sampledPeak_ + kFineStep);
	if (a == profiles_.end() || b == profiles_.end() || c == profiles_.end())
		return false;
	const int x0 = std::lround(roi[0] * kCols), x1 = std::lround(roi[2] * kCols);
	const int y0 = std::lround(roi[1] * kRows), y1 = std::lround(roi[3] * kRows);
	const int count = (x1 - x0) * (y1 - y0);
	if (count < 6)
		return false;
	const int points = count * kTileSide * kTileSide;
	auto contrast = [&](const Grid &g) {
		double energy = 0, sum = 0;
		for (int j = y0; j < y1; ++j)
			for (int i = x0; i < x1; ++i) {
				const Tile &t = g[j * kCols + i];
				sum += t.luma;
				energy += t.gradient;
			}
		return sum > 0 ? energy * points * 1e4 / (sum * sum) : 0.0;
	};
	/* 点按窗口也必须有双侧下降的峰，且回位后与当前图像都仍在峰上。 */
	const double left = contrast(a->second), best = contrast(b->second), right = contrast(c->second);
	const double ref = contrast(confirmedGrid_);
	if (best < kHwFloor || ref < 0.92 * best || std::max(left, right) > 0.96 * best ||
	    std::min(left, right) * kHwMinRise > best)
		return false;
	const double offset = 0.5 * kFineStep * (left - right) / (left + right - 2 * best);
	if (std::abs(sampledPeak_ + offset - confirmed_.pos) > kFineStep / 3)
		return false;
	double light = 0, reference = 0;
	for (int j = y0; j < y1; ++j)
		for (int i = x0; i < x1; ++i) {
			const int k = j * kCols + i;
			light += now[k].luma;
			reference += confirmedGrid_[k].luma;
		}
	/* 点按也会改变测光窗口。去掉整片区域共同的亮度变化，
	 * 仍要求相对纹理分布接近，且清晰度没有明显下降。 */
	if (light < 0.60 * reference || light > 1.60 * reference || reference < points * 12)
		return false;
	const double scale = light / reference;
	const double tolerance = 0.08 + 0.4 * std::abs(scale - 1);
	if (std::abs(contrast(now) - ref) > tolerance * ref)
		return false;
	double diff = 0;
	for (int j = y0; j < y1; ++j)
		for (int i = x0; i < x1; ++i) {
			const int k = j * kCols + i;
			diff += std::abs(now[k].luma - scale * confirmedGrid_[k].luma);
		}
	return diff <= 5 * points;
}

void AutoFocus::onFrame(const uint8_t *pixels, int w, int h, int stride, bool sceneStable,
			const RawFrame *raw, double hwScore, double gain, const float *view,
			int64_t sensorNs, int64_t exposureNs, const float *window)
{
	if (!pixels || w <= 0 || h <= 0)
		return;
	/* setRegion() writes region_ under the lock from the request thread. */
	float region[4];
	double viewW = 1.0;
	bool autoRegion;
	{
		std::lock_guard<std::mutex> lk(m_);
		std::copy(region_, region_ + 4, region);
		autoRegion = defaultRegion_;
		viewW = lastView_[2] - lastView_[0];
	}
	/* 画面仅显示部分视场时，将AF区域换算至当前画面坐标（见AutoFocus.h）。 */
	float imgRegion[4];
	std::copy(region, region + 4, imgRegion);
	if (view && view[2] > view[0] && view[3] > view[1] &&
	    (view[0] > 0.0f || view[1] > 0.0f || view[2] < 1.0f || view[3] < 1.0f)) {
		for (int i = 0; i < 4; i++) {
			const int a = i & 1;   /* 0为x轴，1为y轴 */
			imgRegion[i] = std::clamp((region[i] - view[a]) / (view[a + 2] - view[a]),
						  0.0f, 1.0f);
		}
		/*
		 * 区域基本落在可见范围外时（如点选边缘后放大），按Android规范忽略该区域，
		 * 回退至可见部分中心70%。
		 */
		if (imgRegion[2] - imgRegion[0] < 0.02f || imgRegion[3] - imgRegion[1] < 0.02f) {
			imgRegion[0] = imgRegion[1] = 0.15f;
			imgRegion[2] = imgRegion[3] = 0.85f;
		}
	}
	/* 差分步长按已登记视场lastView_计算，避免低于kViewEps的微小变焦引起步长跳档。
	 * 高增益（暗光）且有FocusFoM时使用硬件统计，否则使用梯度能量（见AutoFocus.h）。 */
	if (gain >= kFoMGainOn)
		highGain_ = true;
	else if (gain <= kFoMGainOff)
		highGain_ = false;
	const int source = hwScore >= 0.0 && highGain_ ? 1 : 2;
	double score =
		source == 1 ? hwScore : gradientEnergy(pixels, w, h, stride, imgRegion, viewW);
	/* 默认窗口内的背景和主体可能不在同一物距。保留外围纹理作参考，
	 * 中部权重更高，应用指定的区域仍按原范围评分。 */
	if (autoRegion && source == 2) {
		const float dx = (imgRegion[2] - imgRegion[0]) * 0.18f;
		const float dy = (imgRegion[3] - imgRegion[1]) * 0.18f;
		const float middle[4] = { imgRegion[0] + dx, imgRegion[1] + dy,
					  imgRegion[2] - dx, imgRegion[3] - dy };
		score = (score + 2 * gradientEnergy(pixels, w, h, stride, middle, viewW)) / 3;
	}

	std::lock_guard<std::mutex> lk(m_);

	auto trusted = [](const PhaseResult &r) {
		return r.valid && r.confidence >= kPdMinConfidence;
	};
	/* 一帧内只有一个相位读数，供触发确认、相位搜索与精调共用。 */
	PhaseResult phase;
	bool measured = false;
	auto measure = [&]() {
		if (measured || !raw || !pdLayout_)
			return phase;
		measured = true;
		/* OV13B10大窗口容易受背景影响。默认区域内优先取中央，
		 * 纹理不足时使用整个窗口。应用指定的点按区域保持原样。 */
		if (defaultRegion_ && std::string_view(pdLayout_->model) == "ov13b10") {
			const float mx = (region_[2] - region_[0]) / 3;
			const float my = (region_[3] - region_[1]) / 3;
			auto center = [&](const PdLayout &layout) {
				return measurePhase(*raw, layout, region_[0] + mx, region_[1] + my,
						    region_[2] - mx, region_[3] - my);
			};
			/* 去除缓变亮度后，大幅失焦时的视差不容易饱和。 */
			PdLayout filtered = *pdLayout_;
			filtered.detrendBlocks = 2;
			phase = center(filtered);
			if (!trusted(phase) || phase.confidence < 0.65)
				phase = center(*pdLayout_);
			if (phase.valid && phase.confidence >= 0.65)
				return phase;
		}
		phase = measurePhase(*raw, *pdLayout_, region_[0], region_[1], region_[2], region_[3]);
		return phase;
	};

	if (frameCount_ < 6)
		++frameCount_;
	/* 镜头状态反映本帧曝光时的马达运动状态：上一帧发出移动指令则本帧报MOVING，随后恢复STATIONARY。 */
	lensState_ = justMoved_ ? ANDROID_LENS_STATE_MOVING : ANDROID_LENS_STATE_STATIONARY;
	justMoved_ = false;

	/*
	 * 不同分数来源量纲不同，不可混入同一搜索曲线。偶发缺统计的帧直接跳过；
	 * 连续kHwSourceFrames帧来源变化后再切换并重启搜索。
	 */
	if (source != scoreSource_) {
		if (++otherSource_ < kHwSourceFrames)
			return;
		otherSource_ = 0;
		const bool initial = scoreSource_ == 0;
		if (initial && scanning_)
			restarted_ = true;
		scoreSource_ = source;
		forgetFocus();
		ALOGI("AF score source: %s", source == 1 ? "hardware focus statistics (FocusFoM)"
							 : "luma gradient energy of the AF region");
		refScore_ = -1.0;
		if (!initial && (scanning_ || (!triggered_ && shouldScan()))) {
			/* 重启搜索仍归属本次点按，保留regionScan_标记并照常精调 */
			const bool tap = regionScan_;
			startScan();
			regionScan_ = tap;
			restarted_ = true;
		} else if (!initial && triggered_) {
			rescanOnUnlock_ = true;
		}
	} else {
		otherSource_ = 0;
	}

	/*
	 * IFE变焦改变打分画面视场，梯度能量不可与变更前直接比较（FocusFoM基于全视场不受影响）。
	 * 空闲时仅重取基准，搜索中待视场稳定kViewSettleFrames帧后重启搜索并保留点按标记。
	 */
	bool viewSkip = false;
	{
		const float v[4] = { view ? view[0] : 0.0f, view ? view[1] : 0.0f,
				     view ? view[2] : 1.0f, view ? view[3] : 1.0f };
		bool changed = false;
		for (int i = 0; i < 4; i++)
			changed = changed || std::fabs(v[i] - lastView_[i]) > kViewEps;
		if (changed) {
			forgetFocus();
			std::copy(v, v + 4, lastView_);
			viewSettle_ = kViewSettleFrames;
			if (source != 1) {
				refScore_ = -1.0;
				stable_ = 0;
			}
			/*
			 * FocusFoM本身不受画面视场影响，但若搜索期间推迟了新的默认区域，
			 * 仍须重启搜索以切至当前可见区域。
			 */
			if (scanning_ && (source != 1 || hasPendingDefault_))
				viewRestart_ = true;
		}
		if (viewSettle_ > 0) {
			viewSettle_--;
			/* 仅跳过打分（位于shouldScan()之后），不影响分步移动、手动对焦与调试固定 */
			viewSkip = source != 1;
		} else if (viewRestart_) {
			viewRestart_ = false;
			if (scanning_) {
				ALOGI("AF view changed by zoom, searching again");
				const bool tap = regionScan_;
				/* 应用搜索期间推迟的默认区域（当前可见范围） */
				if (hasPendingDefault_ && defaultRegion_)
					std::copy(pendingDefault_, pendingDefault_ + 4, region_);
				hasPendingDefault_ = false;
				startScan();
				regionScan_ = tap;
				restarted_ = true;
			}
		}
	}

	if (!lens_ || !lens_->usable())
		return;

	/*
	 * 调试属性debug.gaokun3.camera.af.hold：写入有效码值可将马达固定在该位置并暂停AF
	 * （报INACTIVE），置空或-1恢复正常AF；固定期间逐帧记录分数，用于离线标定对焦曲线。
	 */
	{
		char buf[PROP_VALUE_MAX] = {};
		if (__system_property_get("debug.gaokun3.camera.af.hold", buf) > 0) {
			const int v = atoi(buf);
			holdPos_ = (lens_ && (v < lens_->minPos() || v > lens_->maxPos()))
					   ? -1 : v;
		} else {
			/* 属性清空或未设置时必须重置holdPos_，解除位置固定。 */
			holdPos_ = -1;
		}
	}
	if (holdPos_ >= 0) {
		if (!hold_)
			ALOGW("AF 被属性钉住：保持马达位置 %d，不再自动搜索", holdPos_);
		hold_ = true;
		forgetFocus();
		returning_ = false;
		scanning_ = false;
		moveTarget_ = -1;
		stableSeen_ = 0;
		if (lens_->position() != holdPos_) {
			if (lens_->setPosition(holdPos_)) {
				justMoved_ = true;
				waitForExposure(25);
			}
			return;
		}
		if (!exposureReady(sensorNs, exposureNs))
			return;
		/* 固定状态下逐帧输出(位置, 分数)，便于外部脚本标定对焦曲线。 */
		ALOGI("AF 钉住采样 pos=%d 分数=%.1f", holdPos_, score);
		return;
	}
	if (hold_) {
		ALOGI("AF 钉住解除，恢复自动搜索");
		hold_ = false;
		/* 连续模式解除固定后重搜，避免沿用固定位置分数作为收敛基准。 */
		if (mode_ == Mode::ContinuousPicture || mode_ == Mode::ContinuousVideo)
			startScan();
	}

	if (mode_ == Mode::Off) {
		/* 手动对焦：继续分步移动或启动新移动 */
		if (moveTarget_ >= 0)
			moveTo(moveTarget_);
		else if (manualPos_ >= 0 && lens_->position() != manualPos_)
			moveTo(manualPos_);
		return;
	}

	/* A stepped move continues every frame, whatever else is going on. */
	if (moveTarget_ >= 0) {
		if (!moveTo(moveTarget_)) {
			returning_ = scanning_ = converged_ = false;
			forgetFocus();
		}
		return;
	}

	if (!shouldScan()) {
		scanning_ = false;
		return;
	}
	if (!exposureReady(sensorNs, exposureNs))
		return;
	returning_ = false;
	/* 只有FocusFoM依赖排队时的硬件窗口。其余信号在本帧直接按新区域取样。 */
	if (viewSkip || autoRegion != defaultRegion_ || !std::equal(region, region + 4, region_) ||
	    (source == 1 && window && !std::equal(window, window + 4, region_)))
		return;

	/*
	 * AE未收敛时画面对比度随AGC漂移，必须跳过本帧；不可重启搜索，否则频繁的AGC阶跃
	 * 调整会反复打断扫描并将镜头推至低分平台误收敛。
	 */
	/* 合并模式前几帧的默认曝光可能短暂稳定，第一轮AGC后再比较对比度。 */
	if (!sceneStable || (!pdLayout_ && frameCount_ < 6)) {
		if (!scanning_) {
			if (++stableSeen_ % 40 == 1)
				ALOGI("AF 等 AE 收敛中（第 %d 帧，画面还在变）", stableSeen_);
			return;
		}
		if (++stableSeen_ % 20 == 1)
			ALOGD("AF 跳过不稳定帧（第 %d 帧）", stableSeen_);
		return;
	}
	stableSeen_ = 0;

	/* 稀疏分区均值对失焦较稳定，避免把纹理强度相近的不同画面当成同一场景。 */
	auto signature = [&]() {
		std::array<int, 48> grid{};
		for (int j = 0; j < 24; ++j) {
			const int y = std::min(h - 1, static_cast<int>(h * (imgRegion[1] +
				(imgRegion[3] - imgRegion[1]) * (j + 0.5f) / 24)));
			for (int i = 0; i < 32; ++i) {
				const int x = std::min(w - 1, static_cast<int>(w * (imgRegion[0] +
					(imgRegion[2] - imgRegion[0]) * (i + 0.5f) / 32)));
				grid[(j / 4) * 8 + i / 4] += pixels[static_cast<size_t>(y) * stride + x];
			}
		}
		for (int &v : grid)
			v /= 16;
		return grid;
	};

	const int cur = lens_->position();
	if (!scanning_) {
		if (refScore_ < 0.0) {
			if (!rescanOnUnlock_ && sampledPeak_ >= 0 && converged_ && cur == bestPos_ && score > kHwFloor &&
			    score >= bestScore_ * 0.85 && confirmed_.pos < 0) {
				confirmed_ = {cur, score, measure(), signature()};
				confirmedGrid_ = spatialStats(pixels, w, h, stride, viewW);
				std::copy(region, region + 4, confirmed_.region.begin());
				confirmed_.automatic = defaultRegion_;
				confirmed_.timeNs = monotonicNs();
				if (!defaultRegion_) {
					if (recentTaps_[0].region != confirmed_.region)
						recentTaps_[1] = recentTaps_[0];
					recentTaps_[0] = confirmed_;
				}
			}
			refScore_ = score;        /* 以收敛后首帧稳定画面作为基准分数 */
			stable_ = 0;
			return;
		}
		if (triggered_)
			return;
		/*
		 * 重扫判据同时检测分数上升与下降（覆盖目标移出及从白墙转向有纹理物体两种场景）；
		 * 阈值取max(refScore_*kRescanRel, kHwFloor)，兼顾抗噪与低分场景唤醒。
		 * 具备可信相位时，错位偏离收敛基准pdRef_超过kPdRescan同样触发重扫。
		 */
		const PhaseResult ph = pdRescanOk_ && raw ? measure() : PhaseResult{};
		pdOff_ = trusted(ph) && std::fabs(ph.disparity - pdRef_) > kPdRescan ? pdOff_ + 1 : 0;
		if (pdOff_ >= kRescanFrames) {
			ALOGI("AF phase shows defocus (disparity %+.3f, %+.3f when settled), searching again",
			      ph.disparity, pdRef_);
			startScan();
			return;
		}
		const double delta = std::fabs(score - refScore_);
		if (delta > std::max(refScore_ * kRescanRel, kHwFloor)) {
			if (++stable_ >= kRescanFrames) {
				ALOGI("AF 画面变化（基准 %.1f → %.1f），重新搜索", refScore_, score);
				startScan();
			}
		} else {
			stable_ = 0;
		}
		return;
	}

	auto matches = [&](const Confirmation &record) {
		return record.pos >= 0 && record.automatic == defaultRegion_ &&
		       std::equal(region_, region_ + 4, record.region.begin());
	};
	const Confirmation *prior = matches(confirmed_) ? &confirmed_ : nullptr;
	if (samples_.empty() && !prior && !defaultRegion_) {
		/* 点按返回刚测过的窗口时，可在峰顶附近重新核对。
		 * 仅无相位方向的合并模式还会用历史峰值提示远距离移动。 */
		for (const auto &tap : recentTaps_) {
			if (matches(tap) && (!pdLayout_ || std::abs(cur - tap.pos) <= kFineStep / 3) &&
			    monotonicNs() - tap.timeNs < 10000000000LL) {
				prior = &tap;
				break;
			}
		}
	}
	if (samples_.empty() && prior != &confirmed_ && source == 2 && cur == confirmed_.pos && !defaultRegion_ &&
	    localPeak(spatialStats(pixels, w, h, stride, viewW), imgRegion)) {
		const auto ph = measure();
		if (!pdLayout_ || (trusted(ph) && ph.confidence >= 0.75 && std::abs(ph.disparity) <= 0.035)) {
			ALOGI("AF confirmed local contrast peak at %d", cur);
			bestScore_ = score;
			if (trusted(ph))
				pdAt_[cur] = ph.disparity;
			finishScan(true);
			return;
		}
	}
	if (samples_.empty() && prior) {
		const auto &last = *prior;
		const auto grid = signature();
		double light = 0, reference = 0;
		for (size_t i = 0; i < grid.size(); ++i) {
			light += grid[i];
			reference += last.luma[i];
		}
		const double scale = std::clamp(light / std::max(1.0, reference), 0.6, 1.6);
		double diff = 0;
		for (size_t i = 0; i < grid.size(); ++i)
			diff += std::abs(grid[i] - scale * last.luma[i]);
		/* 手动移焦或改变点按区域后，若构图不变且明显失焦，
		 * 把上次峰值当作首个探测点。到位后必须重新验证。 */
		const int distance = std::abs(cur - last.pos);
		const bool refocus = distance > kFineStep && score < 0.80 * last.score;
		const bool nearby = !pdLayout_ && !defaultRegion_ && distance > kFineStep / 3 &&
				    distance <= kFineStep && std::abs(score - last.score) < 0.10 * last.score;
		if (!moves_ && (refocus || nearby) && diff <= 10 * static_cast<int>(grid.size())) {
			const auto ph = measure();
			if ((!trusted(ph) || (cur - last.pos) * ph.disparity > 0) && moveTo(last.pos)) {
				moves_++;
				origin_ = bestPos_ = last.pos;
				ALOGI("AF probing previous peak at %d", last.pos);
				return;
			}
		}
		const double tolerance = 0.08 + (pdLayout_ ? 0.4 * std::abs(scale - 1) : 0.0);
		if ((cur == last.pos || (!defaultRegion_ && distance <= kFineStep / 3)) &&
		    std::abs(score - last.score) <= tolerance * last.score) {
			const auto ph = measure();
			if (diff <= 6 * static_cast<int>(grid.size()) &&
			    (!pdLayout_ || (trusted(ph) && trusted(last.phase) &&
					     std::abs(ph.disparity - last.phase.disparity) < 0.04))) {
				ALOGI("AF confirmed previous focus at %d", cur);
				bestScore_ = score;
				if (trusted(ph))
					pdAt_[cur] = ph.disparity;
				finishScan(true);
				return;
			}
		}
	}

	/* Phase detection: go where the disparity points, then measure again.
	 * A search started under a configuration without RAW (the AF state
	 * survives a reconfigure) switches to it when RAW frames come, as long as
	 * it has not sampled or moved yet. */
	if (!phaseMode_ && pdLayout_ && raw && moves_ == 0 && samples_.empty()) {
		phaseMode_ = true;
		pdGain_ = pdLayout_->codesPerUnit;
	}
	/*
	 * Without RAW frames (a binned configuration, or several lost buffers in a
	 * row) phase can't work: not a phase failure, so phase-based rescans stay
	 * as they are. One frame without its RAW is just skipped.
	 */
	if (phaseMode_ && raw)
		noRaw_ = 0;
	if (phaseMode_ && !raw && pdLayout_ && ++noRaw_ < 3)
		return;
	if (phaseMode_ && !raw) {
		ALOGI("AF 没有 RAW 帧，改用对比度扫描");
		phaseMode_ = false;
		noRaw_ = 0;
		origin_ = cur;
		samples_.clear();
		bestScore_ = 0.0;
		bestPos_ = cur;
	}
	if (phaseMode_) {
		const PhaseResult ph = measure();
		const bool phaseOk = trusted(ph);
		if (phaseOk)
			pdAt_[cur] = ph.disparity;
		const int lo = std::max(lens_->minPos(), kLensLow);
		const int hi = std::min(lens_->maxPos(), kLensHigh);
		/* A real sample: an interrupted or fallen-back search keeps it. */
		samples_[cur] = score;
		if (score > bestScore_) {
			bestScore_ = score;
			bestPos_ = cur;
		}
		const char *why = "untrusted";
		/* 相位在相邻位置间反号且对比度明显下降，继续追零点容易往复。
		 * 已有的清晰端和低分端可直接用于对比度精调。 */
		if (phaseOk && pdSteps_ && std::abs(cur - bestPos_) <= 3 * kFineStep &&
		    bestScore_ > 1.25 * std::max(score, kHwFloor) &&
		    pdAt_.count(bestPos_) && pdAt_.at(bestPos_) * ph.disparity < 0) {
			ALOGI("AF contrast fell across phase zero at %d, refining near %d", cur, bestPos_);
			phaseMode_ = false;
			pdRescanOk_ = false;
			fineDone_ = true;
		} else if (phaseOk) {
			/* OV13B10小窗口的实测相位斜率更缓。点按处于线性区间时，
			 * 先接近峰值，再用实际测得的斜率修正。 */
			if (!pdSteps_ && !defaultRegion_ && std::string_view(pdLayout_->model) == "ov13b10" &&
			    ph.confidence >= 0.80 && std::abs(ph.disparity) <= 0.20)
				pdGain_ = 560.0;
			/* Secant: codes per unit from the last two measurements. */
			if (pdLastPos_ >= 0 && cur != pdLastPos_) {
				const double dd = ph.disparity - pdLastD_;
				if (std::fabs(dd) >= kPdSecantMinDelta) {
					const double g = (cur - pdLastPos_) / dd;
					if (g >= kPdMinCodesPerUnit && g <= kPdMaxCodesPerUnit)
						pdGain_ = g;
				}
			}
			pdLastPos_ = cur;
			pdLastD_ = ph.disparity;
			const int want = static_cast<int>(std::lround(cur - ph.disparity * pdGain_));
			const int target = std::clamp(want, lo, hi);
			ALOGI("AF 相位 pos=%d 错位=%+.3f 可信度=%.2f 分数=%.1f 系数=%.0f → %d", cur,
			      ph.disparity, ph.confidence, score, pdGain_, target);
			if (std::fabs(ph.disparity) <= kPdDone && pdSteps_ == 0 && !triggered_ && !restarted_ &&
			    !regionScan_) {
				/* 连续模式重搜时若相位在原位即判定合焦，保持镜头不动（见kPdConfirmRise） */
				bestPos_ = cur;
				bestScore_ = score;
				pdRescanOk_ = true;
				finishScan(true);
				return;
			}
			if (std::fabs(ph.disparity) <= kPdDone) {
				/* 相位判定合焦后，在两侧±kFineStep各采一点进行对比度精调（见kPdConfirmRise） */
				bestPos_ = cur;
				bestScore_ = score;
				pdDonePos_ = cur;
				pdConfirm_ = true;
				/*
				 * 清空相位步进阶段遗留样本，避免其恰好落在pdDonePos_±k·kFineStep上
				 * 导致精调误判已采样而提前停止。
				 */
				samples_.clear();
				samples_[cur] = score;
				phaseMode_ = false;
				sweep_.clear();
				const int first = ph.disparity > 0 && !defaultRegion_ ? -1 : 1;
				for (int k : { first, -first }) {
					const int p = std::clamp(cur + k * kFineStep, lo, hi);
					if (p != cur)
						sweep_.push_back(p);
				}
				sweepIdx_ = 0;
				fineDone_ = true;
				ALOGI("AF phase settled at %d, checking contrast around it", cur);
			} else if (target != cur && pdSteps_ < kPdMaxSteps) {
				beginProbing();
				pdSteps_++;
				moves_++;
				if (!moveTo(target))
					finishScan();
				return;
			} else {
				why = target == cur ? "target outside the sweep range" : "out of steps";
			}
		}
		if (phaseMode_) {
			ALOGI("AF phase unusable (%s, confidence %.2f), contrast sweep instead", why,
			      ph.confidence);
			phaseMode_ = false;
			pdRescanOk_ = false;
			/* 相位探测点间距不均，不能当作完整的对比度扫描区间。 */
			origin_ = cur;
			samples_.clear();
			bestScore_ = 0.0;
			bestPos_ = cur;
		}
	}

	/* 逐点记录位置与清晰度分数，便于标定与排障。 */
	ALOGI("AF 采样 pos=%d 分数=%.1f（当前最佳 %d / %.1f）",
	      cur, score, bestPos_, bestScore_);
	/* 原位确认没有新的探测点，可以保留上次的两侧实测值。
	 * 实际开始对比度探测时必须使它们失效。 */
	if (samples_.empty() || (pdConfirm_ && cur == pdDonePos_))
		beginProbing();
	if (source == 2)
		profiles_[cur] = spatialStats(pixels, w, h, stride, viewW);
	samples_[cur] = score;
	/* 精调采样点同步测量相位，供finishScan()插值计算重扫基准pdRef_ */
	if (pdDonePos_ >= 0 && raw) {
		const PhaseResult ph = measure();
		if (trusted(ph))
			pdAt_[cur] = ph.disparity;
	}
	if (score > bestScore_) {
		bestScore_ = score;
		bestPos_ = cur;
	}
	/* 点按区域的第一个邻点已显著更清晰，直接补测新峰的外侧邻点。 */
	if (pdConfirm_ && !defaultRegion_ && bestPos_ != pdDonePos_ &&
	    bestScore_ > kHwMinRise * samples_.at(pdDonePos_)) {
		pdConfirm_ = false;
		sweep_.clear();
	}
	if (!fineDone_ && moves_ < kMaxMoves) {
		const int next = coarseProbe();
		if (next >= 0) {
			moves_++;
			if (!moveTo(next))
				finishScan();
			return;
		}
	}

	/* 取下一个不同于当前位置的探测点；粗扫结束后转入峰值附近细扫。 */
	while (true) {
		int target = -1;
		while (sweepIdx_ < static_cast<int>(sweep_.size())) {
			const int p = sweep_[sweepIdx_++];
			if (!samples_.count(p)) {
				target = p;
				break;
			}
		}
		if (target >= 0 && moves_ >= kMaxMoves) {
			ALOGW("AF 探测次数到上限 %d，按当前最佳结束", kMaxMoves);
			finishScan();
			return;
		}
		if (target >= 0) {
			moves_++;
			if (!moveTo(target))
				finishScan();
			return;
		}
		if (pdConfirm_) {
			/*
			 * 相位确认三点采样完毕：曲线平坦时保留相位结果并由finishScan()做三点抛物线微调；
			 * 存在明显峰值时进入下方fineDone_分支继续向高分侧细扫。
			 */
			double hiS = 0.0, loS = 0.0;
			bool first = true;
			for (int p : { pdDonePos_ - kFineStep, pdDonePos_, pdDonePos_ + kFineStep }) {
				const auto it = samples_.find(std::clamp(p, std::max(lens_->minPos(), kLensLow),
									 std::min(lens_->maxPos(), kLensHigh)));
				if (it == samples_.end())
					continue;
				hiS = first ? it->second : std::max(hiS, it->second);
				loS = first ? it->second : std::min(loS, it->second);
				first = false;
			}
			const double rise = loS > 0.0 ? hiS / loS : 0.0;
			pdConfirm_ = false;
			if (rise < kPdConfirmRise) {
				ALOGI("AF contrast flat around the phase result %d (rise %.3f): keeping it, "
				      "parabola only",
				      pdDonePos_, rise);
				bestPos_ = pdDonePos_;
				const auto it = samples_.find(bestPos_);
				if (it != samples_.end())
					bestScore_ = it->second;
				pdRescanOk_ = true;
				finishScan(true);
				return;
			}
			ALOGI("AF contrast around the phase result %d rises %.3f: refining near %d",
			      pdDonePos_, rise, bestPos_);
		}
		if (fineDone_) {   /* 细扫完成，收敛至最佳点 */
			/* A fine point won: go on outward in kFineStep steps until the
			 * best point's neighbours on both sides are sampled, so that
			 * finishScan() can fit the parabola. */
			const int lo = std::max(lens_->minPos(), kLensLow);
			const int hi = std::min(lens_->maxPos(), kLensHigh);
			for (int p : { bestPos_ - kFineStep, bestPos_ + kFineStep }) {
				if (p < lo || p > hi || samples_.count(p) || moves_ >= kMaxMoves)
					continue;
				moves_++;
				if (!moveTo(p))
					finishScan();
				return;
			}
			if (pdDonePos_ >= 0) {
				/*
				 * 相位结果经对比度精调确认后合焦；若对比度峰偏离相位结果超过2个细扫步长，
				 * 表明当前场景相位偏差过大，后续禁用相位重扫、仅依赖对比度。
				 */
				pdRescanOk_ = std::abs(bestPos_ - pdDonePos_) <= 2 * kFineStep;
				ALOGI("AF contrast peak %d, phase result %d%s", bestPos_, pdDonePos_,
				      pdRescanOk_ ? "" : ": phase biased here, no phase rescans");
				finishScan(true);
				return;
			}
			finishScan();
			return;
		}
		/* Coarse sweep done: sample kFineStep on either side of the best
		 * point, nearer side first; finishScan() fits a parabola through
		 * the three. */
		const int lo = std::max(lens_->minPos(), kLensLow);
		const int hi = std::min(lens_->maxPos(), kLensHigh);
		const int dir = lens_->position() >= bestPos_ ? 1 : -1;
		sweep_.clear();
		for (int k : { 1, -1 }) {
			const int p = std::clamp(bestPos_ + dir * k * kFineStep, lo, hi);
			if (p != bestPos_)
				sweep_.push_back(p);
		}
		sweepIdx_ = 0;
		fineDone_ = true;
		ALOGI("AF 粗扫完成：最佳 %d 分数 %.1f → 细扫 ±%d", bestPos_, bestScore_, kFineStep);
	}
}

void AutoFocus::setRegion(float x0, float y0, float x1, float y1)
{
	applyRegion(x0, y0, x1, y1, true);
}

void AutoFocus::applyRegion(float x0, float y0, float x1, float y1, bool tap)
{
	/* At least 10% of the frame each way (so the grid has a few blocks),
	 * centred on the request, moved inside the frame if needed. */
	constexpr float kMin = 0.10f;
	const float w = std::clamp(x1 - x0, kMin, 1.0f), h = std::clamp(y1 - y0, kMin, 1.0f);
	const float left = std::clamp((x0 + x1 - w) / 2, 0.0f, 1.0f - w);
	const float top = std::clamp((y0 + y1 - h) / 2, 0.0f, 1.0f - h);
	const float region[4] = { left, top, left + w, top + h };

	std::lock_guard<std::mutex> lk(m_);
	if (defaultRegion_ == !tap && std::equal(region, region + 4, region_,
	    [](float a, float b) { return std::abs(a - b) < 1e-5f; })) {
		/* 恢复至当前默认区域时，作废搜索期间挂起的待切换默认区域 */
		if (!tap && defaultRegion_)
			hasPendingDefault_ = false;
		return;
	}
	if (!tap && defaultRegion_) {
		forgetFocus();
		/*
		 * 默认区域随数码变焦更新（clearRegion()每请求调用）：变焦不改变物距，空闲时仅
		 * 重置基准分数；搜索期间先暂存至pendingDefault_，避免单次搜索混用不同区域分数。
		 */
		if (scanning_ && (!samples_.empty() || moves_)) {
			std::copy(region, region + 4, pendingDefault_);
			hasPendingDefault_ = true;
			return;
		}
		std::copy(region, region + 4, region_);
		hasPendingDefault_ = false;
		refScore_ = -1.0;
		/* FocusFoM按请求下发窗口统计，等待在途旧窗口帧排空后再取基准，防止误触发重扫。 */
		waitForExposure(6);
		return;
	}
	std::copy(region, region + 4, region_);
	defaultRegion_ = !tap;
	hasPendingDefault_ = false;
	ALOGI("AF 区域 (%.2f,%.2f)-(%.2f,%.2f)", region_[0], region_[1], region_[2], region_[3]);
	regionChanged(tap);
}

void AutoFocus::region(float out[4]) const
{
	std::lock_guard<std::mutex> lk(m_);
	std::copy(region_, region_ + 4, out);
}

/* Back to the default region is not a tap: a CONTINUOUS_VIDEO START during
 * that scan locks at once. */
/* 默认区域取可见范围(x0, y0)–(x1, y1)中心70%。 */
void AutoFocus::clearRegion(float x0, float y0, float x1, float y1)
{
	const float mx = (x1 - x0) * 0.15f, my = (y1 - y0) * 0.15f;
	applyRegion(x0 + mx, y0 + my, x1 - mx, y1 - my, false);
}

/* Caller holds the lock. In AUTO the app's next trigger searches the new
 * region; the continuous modes search it now. */
void AutoFocus::regionChanged(bool tap)
{
	refScore_ = -1.0;
	if ((mode_ == Mode::ContinuousPicture || mode_ == Mode::ContinuousVideo) && !triggered_) {
		startScan();
		regionScan_ = tap;
		regionAge_ = 0;
	} else if (scanning_) {
		/* 已触发搜索进行中发生区域变化时从头重搜，避免混用两块区域的分数，同时保留触发与点按标记。 */
		const bool wasTap = regionScan_;
		startScan();
		regionScan_ = wasTap || tap;
		restarted_ = true;
	} else if (triggered_) {
		rescanOnUnlock_ = true;
	}
}

void AutoFocus::setPhaseLayout(const PdLayout *layout)
{
	std::lock_guard<std::mutex> lk(m_);
	if (layout != pdLayout_)
		forgetFocus();
	pdLayout_ = layout;
}

bool AutoFocus::wantsRaw(int64_t sensorNs, int64_t exposureNs) const
{
	std::lock_guard<std::mutex> lk(m_);
	if (!lens_ || !lens_->usable() || hold_ || mode_ == Mode::Off || moveTarget_ >= 0)
		return false;
	if (readyNs_) {
		const auto start = exposureStart(sensorNs, exposureNs);
		if (start && start < readyNs_)
			return false;
	}
	return scanning_ || (converged_ && refScore_ < 0 && confirmed_.pos < 0) ||
	       (!triggered_ && (mode_ == Mode::ContinuousPicture || mode_ == Mode::ContinuousVideo));
}

uint8_t AutoFocus::afState() const
{
	std::lock_guard<std::mutex> lk(m_);
	if (!lens_ || !lens_->usable() || mode_ == Mode::Off || hold_)
		return ANDROID_CONTROL_AF_STATE_INACTIVE;
	if (mode_ == Mode::Auto) {
		if (!triggered_)
			return ANDROID_CONTROL_AF_STATE_INACTIVE;
		if (scanning_ || returning_)
			return ANDROID_CONTROL_AF_STATE_ACTIVE_SCAN;
		return converged_ ? ANDROID_CONTROL_AF_STATE_FOCUSED_LOCKED
				  : ANDROID_CONTROL_AF_STATE_NOT_FOCUSED_LOCKED;
	}
	/* 连续模式状态机仅含PASSIVE_*与*_LOCKED（无ACTIVE_SCAN）；扫描中收到START时
	 * 继续上报PASSIVE_SCAN，待扫描结束后直接进入锁定态。 */
	if (scanning_ || (returning_ && !(triggered_ && mode_ == Mode::ContinuousVideo)))
		return ANDROID_CONTROL_AF_STATE_PASSIVE_SCAN;
	if (triggered_)
		return converged_ ? ANDROID_CONTROL_AF_STATE_FOCUSED_LOCKED
				  : ANDROID_CONTROL_AF_STATE_NOT_FOCUSED_LOCKED;
	return converged_ ? ANDROID_CONTROL_AF_STATE_PASSIVE_FOCUSED
			  : ANDROID_CONTROL_AF_STATE_PASSIVE_UNFOCUSED;
}

uint8_t AutoFocus::lensState() const
{
	std::lock_guard<std::mutex> lk(m_);
	return lensState_;
}

void AutoFocus::setManualFocus(float diopters)
{
	std::lock_guard<std::mutex> lk(m_);
	if (!lens_ || !lens_->usable())
		return;
	/* 限制在有效搜索范围内，避开低端弹簧预压死区与高端止位（见kLensLow） */
	const int lo = std::max(lens_->minPos(), kLensLow);
	const int hi = std::min(lens_->maxPos(), kLensHigh);
	if (hi <= lo)
		return;
	/* focusDistance()的反函数 */
	const float t = std::clamp(diopters / kMinFocusDiopters, 0.0f, 1.0f);
	const int pos = lo + static_cast<int>(std::lround(t * (hi - lo)));
	if (pos != manualPos_) {
		manualPos_ = pos;
		/* 若当前正在分步移动，直接更新目标位置 */
		if (moveTarget_ >= 0 && mode_ == Mode::Off)
			moveTarget_ = pos;
	}
}

float AutoFocus::focusDistance() const
{
	std::lock_guard<std::mutex> lk(m_);
	if (!lens_ || !lens_->usable())
		return 0.0f;
	const int lo = std::max(lens_->minPos(), kLensLow);
	const int hi = std::min(lens_->maxPos(), kLensHigh);
	if (hi <= lo)
		return 0.0f;
	/*
	 * UNCALIBRATED标称映射：搜索范围下限对应无穷远（0屈光度），上限对应最近对焦距离，
	 * 范围外（如调试固定）钳位至端点，保证单调性。
	 */
	const int pos = std::clamp(lens_->position(), lo, hi);
	return kMinFocusDiopters * static_cast<float>(pos - lo) / static_cast<float>(hi - lo);
}

} /* namespace gaokun3 */
