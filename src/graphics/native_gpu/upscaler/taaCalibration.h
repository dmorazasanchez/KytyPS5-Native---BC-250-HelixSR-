// Runtime calibration of a title's own TAA pass found by static discovery (adapter taa_static_v1): what only data can
// tell, measured in the first seconds of play while the title's TAA still runs. Pure logic (no GPU, no guest memory):
// the native upscaler feeds it per-frame samples and reads the verdicts. Unit test: taaCalibrationTest.cpp.
//
//   Jitter      a pair of adjacent floats in the TAA's constants that cycles: small, centred on zero, changing every
//               frame and repeating (Halton-like); its magnitude against the render size gives the units.
//   Exposure    the TAA output's mean luminance over its colour input's, per frame; ~1: none, else the constant that
//               tracks that ratio frame by frame (Demon's Souls multiplies by its exposure).
//   Vectors     the previous frame's luminance moved by each candidate convention (units x sign per axis) against
//               the current one, on moving textured pixels; the convention that predicts the frame wins, clearly ahead
//               of no motion and of the runner-up, over several frame pairs.
//   Depth       reversed Z (far = 0) when most of a frame's depth lies near 0.
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <map>
#include <optional>
#include <vector>

namespace NativeUpscaler::TaaCalibration {

// ---- jitter ---------------------------------------------------------------------------------------------------------
enum class JitterUnits { Pixels, Uv, Ndc };
struct JitterFound {
	uint32_t    source = 0; // which constant block (index into the frames' blocks)
	uint32_t    dword  = 0; // first of the pair
	JitterUnits units  = JitterUnits::Pixels;
	double      max_x = 0, max_y = 0;
};
// frames[f][b] = the floats of constant block b in frame f (same block sizes every frame). render: the TAA's input size.
inline std::optional<JitterFound> FindJitter(const std::vector<std::vector<std::vector<float>>>& frames, uint32_t render_w,
                                             uint32_t render_h) {
	if (frames.size() < 16 || render_w == 0 || render_h == 0) return std::nullopt;
	const size_t blocks = frames[0].size();
	std::optional<JitterFound> best;
	double                     best_score = 0;
	for (size_t b = 0; b < blocks; b++) {
		const size_t n = frames[0][b].size();
		for (size_t i = 0; i + 1 < n; i++) {
			double mx = 0, my = 0, sx = 0, sy = 0;
			int    changes = 0, finite = 0;
			std::map<std::pair<float, float>, int> distinct;
			bool   ok = true;
			for (size_t f = 0; f < frames.size() && ok; f++) {
				if (frames[f].size() != blocks || frames[f][b].size() != n) {
					ok = false;
					break;
				}
				const float x = frames[f][b][i], y = frames[f][b][i + 1];
				if (!std::isfinite(x) || !std::isfinite(y)) {
					ok = false;
					break;
				}
				finite++;
				mx = std::max(mx, std::fabs(static_cast<double>(x)));
				my = std::max(my, std::fabs(static_cast<double>(y)));
				sx += x;
				sy += y;
				distinct[{x, y}]++;
				if (f > 0 && (x != frames[f - 1][b][i] || y != frames[f - 1][b][i + 1])) changes++;
			}
			if (!ok || finite == 0 || mx == 0 || my == 0) continue;
			// Changes nearly every frame, takes several distinct values that come back (a sequence, not noise or a counter).
			const double change_rate = static_cast<double>(changes) / static_cast<double>(frames.size() - 1);
			if (change_rate < 0.8 || distinct.size() < 4 || distinct.size() > frames.size() * 3 / 4 + 1) continue;
			const double mean_x = sx / finite, mean_y = sy / finite;
			// Sub-pixel: in pixels |v| <= 0.5 (a little margin), in UV <= 0.5/size, in NDC <= 1/size.
			JitterUnits units;
			const double kx = mx * render_w, ky = my * render_h;
			if (mx <= 0.55 && my <= 0.55 && mx >= 0.1 && my >= 0.1) {
				units = JitterUnits::Pixels;
			} else if (kx <= 0.6 && ky <= 0.6 && kx >= 0.1 && ky >= 0.1) {
				units = JitterUnits::Uv;
			} else if (kx <= 1.2 && ky <= 1.2 && kx >= 0.2 && ky >= 0.2) {
				units = JitterUnits::Ndc;
			} else {
				continue;
			}
			const double m = std::max(mx, my);
			if (std::fabs(mean_x) > 0.35 * m || std::fabs(mean_y) > 0.35 * m) continue; // centred on zero
			const double score = change_rate + 1.0 / (1.0 + std::fabs(mean_x) / m + std::fabs(mean_y) / m);
			if (!best || score > best_score) {
				best       = JitterFound {static_cast<uint32_t>(b), static_cast<uint32_t>(i), units, mx, my};
				best_score = score;
			}
		}
	}
	return best;
}

// ---- exposure -------------------------------------------------------------------------------------------------------
struct ExposureFound {
	bool     none   = true; // output and input in the same space (ratio ~1)
	uint32_t source = 0, dword = 0;
	double   mean_ratio = 1;
};
// ratio[f] = mean luminance of the TAA output / of its colour input in frame f; frames as for FindJitter.
inline std::optional<ExposureFound> FindExposure(const std::vector<double>& ratio, const std::vector<std::vector<std::vector<float>>>& frames) {
	if (ratio.size() < 8 || ratio.size() != frames.size()) return std::nullopt;
	double sum = 0;
	for (double r: ratio) sum += r;
	const double mean = sum / ratio.size();
	int          near1 = 0;
	for (double r: ratio) near1 += std::fabs(r - 1.0) < 0.04 ? 1 : 0;
	if (near1 >= static_cast<int>(ratio.size() * 9 / 10)) return ExposureFound {true, 0, 0, mean};
	// The constant that tracks the ratio: within 6% in at least 85% of the frames, and not a constant 1.
	const size_t blocks = frames[0].size();
	for (size_t b = 0; b < blocks; b++) {
		for (size_t i = 0; i < frames[0][b].size(); i++) {
			int hits = 0;
			for (size_t f = 0; f < frames.size(); f++) {
				if (frames[f].size() != blocks || frames[f][b].size() <= i) {
					hits = -1;
					break;
				}
				const double c = frames[f][b][i];
				hits += std::isfinite(c) && c > 0 && std::fabs(c / ratio[f] - 1.0) < 0.06 ? 1 : 0;
			}
			if (hits >= static_cast<int>(frames.size() * 85 / 100) && std::fabs(mean - 1.0) > 0.04) {
				return ExposureFound {false, static_cast<uint32_t>(b), static_cast<uint32_t>(i), mean};
			}
		}
	}
	return std::nullopt;
}

// ---- motion vectors -------------------------------------------------------------------------------------------------
// A convention: previous position - current position (render pixels) = (sx * v.x * ux, sy * v.y * uy), v the stored
// vector and u = render size (UV units), half of it (NDC) or 1 (pixels). FSR: previous = current + v * scale, so
// scale = (sx * ux, sy * uy).
struct Convention {
	int         sx = -1, sy = -1;
	JitterUnits units = JitterUnits::Uv;
	[[nodiscard]] double Ux(uint32_t w) const { return units == JitterUnits::Uv ? w : units == JitterUnits::Ndc ? w * 0.5 : 1.0; }
	[[nodiscard]] double Uy(uint32_t h) const { return units == JitterUnits::Uv ? h : units == JitterUnits::Ndc ? h * 0.5 : 1.0; }
};
inline std::vector<Convention> Conventions() {
	std::vector<Convention> out;
	for (JitterUnits u: {JitterUnits::Uv, JitterUnits::Ndc, JitterUnits::Pixels}) {
		for (int sx: {-1, 1}) {
			for (int sy: {-1, 1}) out.push_back({sx, sy, u});
		}
	}
	return out;
}
// One frame pair at guide size (gw x gh, `factor` render pixels per guide pixel): mean absolute luminance error of the
// previous frame moved by each convention, over moving textured pixels; index Conventions().size() = no motion.
// Returns empty when too few pixels move.
inline std::vector<double> ScorePair(const float* prev_luma, const float* cur_luma, const float* mv /* 2 per pixel */, uint32_t gw,
                                     uint32_t gh, uint32_t pitch /* elements */, uint32_t factor, uint32_t render_w, uint32_t render_h) {
	const auto conv = Conventions();
	std::vector<double> err(conv.size() + 1, 0.0);
	std::vector<int>    cnt(conv.size() + 1, 0);
	auto at = [&](const float* p, int x, int y) {
		x = std::clamp(x, 0, static_cast<int>(gw) - 1);
		y = std::clamp(y, 0, static_cast<int>(gh) - 1);
		return p[static_cast<size_t>(y) * pitch + x];
	};
	int                 moving = 0;
	std::vector<double> dx(conv.size()), dy(conv.size());
	for (uint32_t y = 2; y + 2 < gh; y += 2) {
		for (uint32_t x = 2; x + 2 < gw; x += 2) {
			const float vx = mv[(static_cast<size_t>(y) * pitch + x) * 2], vy = mv[(static_cast<size_t>(y) * pitch + x) * 2 + 1];
			if (!std::isfinite(vx) || !std::isfinite(vy)) continue;
			const float c = at(cur_luma, x, y);
			// texture: a pixel whose neighbours differ (a flat patch fits any motion)
			const float tex = std::fabs(at(cur_luma, x + 1, y) - at(cur_luma, x - 1, y)) + std::fabs(at(cur_luma, x, y + 1) - at(cur_luma, x, y - 1));
			if (!(tex > 0.01f * (c + 0.01f))) continue;
			// moving: at least one convention moves it by a guide pixel; every convention is scored on the same pixels
			// (a wrong scale lands far away and scores badly by itself)
			bool any = false;
			for (size_t k = 0; k < conv.size(); k++) {
				dx[k] = conv[k].sx * vx * conv[k].Ux(render_w) / factor;
				dy[k] = conv[k].sy * vy * conv[k].Uy(render_h) / factor;
				any   = any || std::hypot(dx[k], dy[k]) >= 1.0;
			}
			if (!any) continue;
			moving++;
			for (size_t k = 0; k < conv.size(); k++) {
				const float p = at(prev_luma, static_cast<int>(std::lround(x + dx[k])), static_cast<int>(std::lround(y + dy[k])));
				err[k] += std::fabs(p - c) / (c + 0.05f);
				cnt[k]++;
			}
			err[conv.size()] += std::fabs(at(prev_luma, x, y) - c) / (c + 0.05f);
			cnt[conv.size()]++;
		}
	}
	if (moving < 2000) return {};
	for (size_t k = 0; k < err.size(); k++) err[k] = cnt[k] > 0 ? err[k] / cnt[k] : 1e9;
	return err;
}
// The convention several frame pairs agree on: best in each, ahead of no motion by 15% and of the runner-up by 8%.
struct VectorVotes {
	std::vector<int> wins = std::vector<int>(Conventions().size(), 0);
	int              pairs = 0, decisive = 0;
	void Add(const std::vector<double>& err) {
		if (err.empty()) return;
		pairs++;
		const size_t nm = Conventions().size();
		size_t       best = 0, second = 1;
		for (size_t k = 0; k < nm; k++) {
			if (err[k] < err[best]) best = k;
		}
		second = best == 0 ? 1 : 0;
		for (size_t k = 0; k < nm; k++) {
			if (k != best && err[k] < err[second]) second = k;
		}
		if (err[best] < 0.85 * err[nm] && err[best] < 0.92 * err[second]) {
			wins[best]++;
			decisive++;
		}
	}
	[[nodiscard]] std::optional<Convention> Verdict(int need = 4) const {
		if (decisive < need) return std::nullopt;
		const size_t best = static_cast<size_t>(std::max_element(wins.begin(), wins.end()) - wins.begin());
		if (wins[best] * 4 < decisive * 3) return std::nullopt; // three quarters agree
		return Conventions()[best];
	}
};

// ---- depth ----------------------------------------------------------------------------------------------------------
// Reversed Z: the far plane at 0, so most of a frame (scenery, sky) lies near 0; conventional Z the reverse.
inline std::optional<bool> DepthInverted(const float* depth, size_t n) {
	if (n == 0) return std::nullopt;
	size_t low = 0, high = 0, valid = 0;
	for (size_t i = 0; i < n; i += 7) {
		const float d = depth[i];
		if (!std::isfinite(d) || d < 0.0f || d > 1.0f) continue;
		valid++;
		low += d < 0.1f ? 1 : 0;
		high += d > 0.9f ? 1 : 0;
	}
	if (valid < 1000) return std::nullopt;
	if (low > high * 3 && low > valid / 3) return true;
	if (high > low * 3 && high > valid / 3) return false;
	return std::nullopt;
}

// ---- jitter from the image (a title whose TAA reads no jitter, only weights derived from it: Grand Theft Auto VI) ----
// Where nothing moves (motion vectors ~0), the content of two consecutive jittered frames is displaced by exactly the
// change of the camera jitter: content rendered with jitter J shows at its unjittered position + J (FidelityFX's
// convention: the sample at a pixel centre is the unjittered point centre - J). StaticShift measures that sub-pixel
// displacement (render pixels, x right, y down); FitJitter finds the constant pair whose frame-to-frame change it is.
struct Shift {
	double   dx = 0, dy = 0;
	uint32_t n  = 0;
};
// prev / cur: luminance planes (w x h, `pitch` elements, one plane pixel = `factor` render pixels); mv: 2 floats a pixel.
// still: the largest |motion vector| component counted as no motion, in the vectors' own units.
inline std::optional<Shift> StaticShift(const float* prev, const float* cur, const float* mv, uint32_t w, uint32_t h, uint32_t pitch,
                                        uint32_t factor, float still) {
	auto L = [](float v) { return v / (v + 0.18f); }; // compresses highlights so they do not dominate the fit
	double m[3][3] {}, v[3] {};
	uint32_t n = 0;
	for (uint32_t y = 2; y + 2 < h; y++) {
		for (uint32_t x = 2; x + 2 < w; x++) {
			const size_t i = static_cast<size_t>(y) * pitch + x;
			bool static_here = true;
			for (const size_t k: {i, i - 1, i + 1, i - pitch, i + pitch}) {
				const float vx = mv[k * 2], vy = mv[k * 2 + 1];
				static_here = static_here && std::isfinite(vx) && std::isfinite(vy) && std::fabs(vx) <= still && std::fabs(vy) <= still;
			}
			if (!static_here) continue;
			const float s[6] = {prev[i - 1], prev[i + 1], prev[i - pitch], prev[i + pitch], prev[i], cur[i]};
			const float t[4] = {cur[i - 1], cur[i + 1], cur[i - pitch], cur[i + pitch]};
			bool ok = true;
			for (float q: s) ok = ok && std::isfinite(q) && q >= 0.0f && q < 65504.0f;
			for (float q: t) ok = ok && std::isfinite(q) && q >= 0.0f && q < 65504.0f;
			if (!ok) continue;
			const double gx = 0.25 * (L(s[1]) - L(s[0]) + L(t[1]) - L(t[0]));
			const double gy = 0.25 * (L(s[3]) - L(s[2]) + L(t[3]) - L(t[2]));
			const double dt = L(s[5]) - L(s[4]);
			if (gx * gx + gy * gy < 1e-6 || std::fabs(dt) > 0.15) continue; // flat, or something else changed there
			// dt = -(gx dx + gy dy) + e  (e: a brightness change between the frames)
			const double r[3] = {-gx, -gy, 1.0};
			for (int a = 0; a < 3; a++) {
				for (int b = 0; b < 3; b++) m[a][b] += r[a] * r[b];
				v[a] += r[a] * dt;
			}
			n++;
		}
	}
	if (n < 4000) return std::nullopt;
	// 3x3 solve (Cramer); a 2x2 gradient part close to singular (one-directional texture) is no measurement
	auto det3 = [](const double a[3][3]) {
		return a[0][0] * (a[1][1] * a[2][2] - a[1][2] * a[2][1]) - a[0][1] * (a[1][0] * a[2][2] - a[1][2] * a[2][0]) +
		       a[0][2] * (a[1][0] * a[2][1] - a[1][1] * a[2][0]);
	};
	const double d = det3(m);
	const double g2 = m[0][0] * m[1][1] - m[0][1] * m[0][1];
	if (!(std::fabs(d) > 1e-12) || g2 < 0.05 * m[0][0] * m[1][1]) return std::nullopt;
	double sol[2];
	for (int c = 0; c < 2; c++) {
		double a[3][3];
		for (int r = 0; r < 3; r++) {
			for (int k = 0; k < 3; k++) a[r][k] = k == c ? v[r] : m[r][k];
		}
		sol[c] = det3(a) / d;
	}
	if (!std::isfinite(sol[0]) || !std::isfinite(sol[1]) || std::fabs(sol[0]) > 1.5 || std::fabs(sol[1]) > 1.5) return std::nullopt;
	return Shift {sol[0] * factor, sol[1] * factor, n};
}
// The same displacement where things move: the previous frame is first moved by the motion vectors (bilinear, prev
// position = x + kx * mv.x, y + ky * mv.y in plane pixels), what remains is the change of the jitter. Pixels whose
// neighbours move differently (edges of moving things, disocclusions) are left out.
inline std::optional<Shift> CompensatedShift(const float* prev, const float* cur, const float* mv, uint32_t w, uint32_t h, uint32_t pitch,
                                             uint32_t factor, double kx, double ky, double max_motion) {
	auto L = [](double v) { return v / (v + 0.18); };
	auto ok = [](float q) { return std::isfinite(q) && q >= 0.0f && q < 65504.0f; };
	double m[3][3] {}, v[3] {};
	uint32_t n = 0;
	for (uint32_t y = 3; y + 3 < h; y++) {
		for (uint32_t x = 3; x + 3 < w; x++) {
			const size_t i  = static_cast<size_t>(y) * pitch + x;
			const float  vx = mv[i * 2], vy = mv[i * 2 + 1];
			if (!std::isfinite(vx) || !std::isfinite(vy)) continue;
			const double mx = kx * vx, my = ky * vy;
			if (std::fabs(mx) > max_motion || std::fabs(my) > max_motion) continue;
			bool coherent = true;
			for (const size_t k: {i - 1, i + 1, i - pitch, i + pitch}) {
				const float ax = mv[k * 2], ay = mv[k * 2 + 1];
				coherent = coherent && std::isfinite(ax) && std::isfinite(ay) && std::fabs(kx * ax - mx) < 0.05 && std::fabs(ky * ay - my) < 0.05;
			}
			if (!coherent) continue;
			const double px = x + mx, py = y + my;
			if (px < 2 || py < 2 || px > w - 3 || py > h - 3) continue;
			const int    x0 = static_cast<int>(std::floor(px)), y0 = static_cast<int>(std::floor(py));
			const double fx = px - x0, fy = py - y0;
			const size_t q  = static_cast<size_t>(y0) * pitch + x0;
			const float  p00 = prev[q], p10 = prev[q + 1], p01 = prev[q + pitch], p11 = prev[q + pitch + 1];
			const float  c = cur[i], cl = cur[i - 1], cr = cur[i + 1], cu = cur[i - pitch], cd = cur[i + pitch];
			if (!(ok(p00) && ok(p10) && ok(p01) && ok(p11) && ok(c) && ok(cl) && ok(cr) && ok(cu) && ok(cd))) continue;
			const double wp = (L(p00) * (1 - fx) + L(p10) * fx) * (1 - fy) + (L(p01) * (1 - fx) + L(p11) * fx) * fy;
			const double gx = 0.5 * (L(cr) - L(cl)), gy = 0.5 * (L(cd) - L(cu));
			const double dt = L(c) - wp;
			if (gx * gx + gy * gy < 1e-6 || std::fabs(dt) > 0.15) continue;
			const double r[3] = {-gx, -gy, 1.0};
			for (int a2 = 0; a2 < 3; a2++) {
				for (int b2 = 0; b2 < 3; b2++) m[a2][b2] += r[a2] * r[b2];
				v[a2] += r[a2] * dt;
			}
			n++;
		}
	}
	if (n < 4000) return std::nullopt;
	auto det3 = [](const double a3[3][3]) {
		return a3[0][0] * (a3[1][1] * a3[2][2] - a3[1][2] * a3[2][1]) - a3[0][1] * (a3[1][0] * a3[2][2] - a3[1][2] * a3[2][0]) +
		       a3[0][2] * (a3[1][0] * a3[2][1] - a3[1][1] * a3[2][0]);
	};
	const double d  = det3(m);
	const double g2 = m[0][0] * m[1][1] - m[0][1] * m[0][1];
	if (!(std::fabs(d) > 1e-12) || g2 < 0.05 * m[0][0] * m[1][1]) return std::nullopt;
	double sol[2];
	for (int c2 = 0; c2 < 2; c2++) {
		double a3[3][3];
		for (int r2 = 0; r2 < 3; r2++) {
			for (int k = 0; k < 3; k++) a3[r2][k] = k == c2 ? v[r2] : m[r2][k];
		}
		sol[c2] = det3(a3) / d;
	}
	if (!std::isfinite(sol[0]) || !std::isfinite(sol[1]) || std::fabs(sol[0]) > 1.5 || std::fabs(sol[1]) > 1.5) return std::nullopt;
	return Shift {sol[0] * factor, sol[1] * factor, n};
}
struct JitterFit {
	uint32_t block = 0, dword_x = 0, dword_y = 0;
	double   kx = 0, ky = 0;   // render pixels per constant unit, sign included (FidelityFX jitter = value x k)
	double   rx = 0, ry = 0;   // correlation of the measured displacement with the constant's change, per axis
	int      pairs = 0;
	double   max_x = 0, max_y = 0; // the largest |value| per axis
	double   fit_kx = 0, fit_ky = 0; // the regression's own slopes (the image measurement reads short on fine detail)
	[[nodiscard]] double Score() const { return std::min(std::fabs(rx), std::fabs(ry)); }
};
// cur[k] / prev[k]: the constant blocks of the frames after / before shift k. Pairs: adjacent dwords, or 4 apart (a
// column of a column-major matrix). Returns the best candidates, best first; k snapped to pixels / UV / NDC units when close.
inline std::vector<JitterFit> FitJitter(const std::vector<std::vector<std::vector<float>>>& cur, const std::vector<std::vector<std::vector<float>>>& prev,
                                        const std::vector<Shift>& shifts, uint32_t render_w, uint32_t render_h, size_t keep = 5) {
	std::vector<JitterFit> out;
	if (cur.size() != shifts.size() || prev.size() != shifts.size() || shifts.size() < 12) return out;
	const size_t blocks = cur[0].size();
	for (size_t b = 0; b < blocks; b++) {
		const size_t n = cur[0][b].size();
		bool same = true;
		for (size_t k = 0; k < shifts.size() && same; k++) same = cur[k].size() == blocks && prev[k].size() == blocks && cur[k][b].size() == n && prev[k][b].size() == n;
		if (!same) continue;
		for (size_t i = 0; i < n; i++) {
			for (size_t off: {size_t {1}, size_t {4}}) {
				const size_t j = i + off;
				if (j >= n) continue;
				double sxx = 0, sdx = 0, sdd = 0, syy = 0, sdy = 0, see = 0;
				double mx = 0, mx2 = 0, my = 0, my2 = 0; // the values themselves: a jitter sequence is centred on zero
				int    moved = 0, used = 0;
				double ax_max = 0, ay_max = 0;
				bool   ok    = true;
				for (size_t k = 0; k < shifts.size() && ok; k++) {
					const double dX = static_cast<double>(cur[k][b][i]) - prev[k][b][i], dY = static_cast<double>(cur[k][b][j]) - prev[k][b][j];
					if (std::isnan(dX) || std::isnan(dY)) continue; // (that frame's block was not read)
					ok = std::isfinite(dX) && std::isfinite(dY) && std::fabs(dX) < 1e3 && std::fabs(dY) < 1e3;
					used++;
					if (dX != 0.0 && dY != 0.0) moved++;
					mx += cur[k][b][i]; mx2 += static_cast<double>(cur[k][b][i]) * cur[k][b][i];
					my += cur[k][b][j]; my2 += static_cast<double>(cur[k][b][j]) * cur[k][b][j];
					ax_max = std::max(ax_max, std::fabs(static_cast<double>(cur[k][b][i])));
					ay_max = std::max(ay_max, std::fabs(static_cast<double>(cur[k][b][j])));
					sxx += dX * dX; sdx += shifts[k].dx * dX; sdd += shifts[k].dx * shifts[k].dx;
					syy += dY * dY; sdy += shifts[k].dy * dY; see += shifts[k].dy * shifts[k].dy;
				}
				if (!ok || used < 12 || moved < used * 3 / 4 || sxx <= 0 || syy <= 0 || sdd <= 0 || see <= 0) continue;
				{ // centred: |mean| well under the spread (filter weights derived from the jitter are all positive: not jitter)
					const double kn = static_cast<double>(used);
					const double ax = mx / kn, ay = my / kn, vx = mx2 / kn - ax * ax, vy = my2 / kn - ay * ay;
					if (!(vx > 0 && vy > 0) || std::fabs(ax) > 0.6 * std::sqrt(vx) || std::fabs(ay) > 0.6 * std::sqrt(vy)) continue;
				}
				JitterFit f;
				f.block = static_cast<uint32_t>(b); f.dword_x = static_cast<uint32_t>(i); f.dword_y = static_cast<uint32_t>(j);
				f.kx = sdx / sxx; f.ky = sdy / syy;
				f.rx = sdx / std::sqrt(sxx * sdd); f.ry = sdy / std::sqrt(syy * see);
				f.pairs = used;
				f.max_x = ax_max;
				f.max_y = ay_max;
				if (f.Score() < 0.5) continue;
				out.push_back(f);
			}
		}
	}
	std::sort(out.begin(), out.end(), [](const JitterFit& a, const JitterFit& b) { return a.Score() > b.Score(); });
	// The same series stored twice (a copy of the constants) is one candidate, not a runner-up.
	std::vector<JitterFit> unique;
	for (const auto& f: out) {
		bool dup = false;
		for (const auto& u: unique) dup = dup || (u.rx == f.rx && u.ry == f.ry && u.kx == f.kx && u.ky == f.ky);
		if (!dup) unique.push_back(f);
	}
	out = std::move(unique);
	if (out.size() > keep) out.resize(keep);
	// Units from the values' own size (a Halton-like jitter reaches ~0.5 pixel), the sign from the fit: pixels (max ~0.5),
	// UV (max x w ~0.5) or NDC (max x w ~1). The fitted slope gives the sign; its size only has to be plausible
	// ([0.05, 1.6] of the unit): GTA VI 11-27 measured 0.11..0.49 of NDC at r 0.93..0.99 (fine detail reads short).
	for (auto& f: out) {
		f.fit_kx = f.kx;
		f.fit_ky = f.ky;
		const double units_x[3] = {1.0, static_cast<double>(render_w), 0.5 * render_w};
		const double units_y[3] = {1.0, static_cast<double>(render_h), 0.5 * render_h};
		int    best = -1;
		double err  = 1e9;
		for (int u = 0; u < 3; u++) {
			const double px = f.max_x * units_x[u], py = f.max_y * units_y[u]; // the largest jitter in pixels in that unit
			const double e  = std::fabs(std::log(px / 0.5)) + std::fabs(std::log(py / 0.5));
			const double sx = std::fabs(f.kx) / units_x[u], sy = std::fabs(f.ky) / units_y[u];
			if (px > 0.25 && px < 0.8 && py > 0.25 && py < 0.8 && sx > 0.05 && sx < 1.6 && sy > 0.05 && sy < 1.6 && e < err) {
				err  = e;
				best = u;
			}
		}
		if (best >= 0) {
			f.kx = f.kx < 0 ? -units_x[best] : units_x[best];
			f.ky = f.ky < 0 ? -units_y[best] : units_y[best];
		} else {
			f.rx = f.ry = 0; // no consistent unit: not a jitter
		}
	}
	std::sort(out.begin(), out.end(), [](const JitterFit& a, const JitterFit& b) { return a.Score() > b.Score(); });
	return out;
}

} // namespace NativeUpscaler::TaaCalibration
