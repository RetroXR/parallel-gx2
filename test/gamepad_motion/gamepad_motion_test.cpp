#include "input/motion/MotionHandler.h"
#include "input/motion/VPADDirectionReference.h"
#include <array>
#include <cstdlib>
#include <cstdio>

using Matrix = std::array<float, 9>;
constexpr Matrix flat = {1, 0, 0, 0, 1, 0, 0, 0, 1};
constexpr Matrix upright = {1, 0, 0, 0, 0, -1, 0, 1, 0};
constexpr Matrix turnRight = {0, 0, 1, 0, 1, 0, -1, 0, 0};

static void expect(const Matrix& actual, const Matrix& expected, float tolerance)
{
	for (size_t i = 0; i < actual.size(); ++i)
		if (!(std::abs(actual[i] - expected[i]) < tolerance))
		{
			std::fprintf(stderr, "axis component %zu: expected %.4f, got %.4f\n", i, expected[i], actual[i]);
			std::abort();
		}
}

// Start the core with a stationary pad. Nintendo Land sets identity at boot.
// Lay it down later, leave it there, then lift the top edge until upright.
static void replay(float startDegrees, int hz)
{
	WiiUMotionHandler sensor;
	sensor.setExactSensors(true);
	VPADDirectionReference ref;
	VPADAccRevise revise;
	double correction = 0;
	const float start = deg2rad(startDegrees);
	const float dt = 1.0f / hz;
	for (int i = 1; i <= 25 * hz; ++i)
	{
		float t = i * dt;
		float pitch = start, rate = 0;
		if (i > 15 * hz)
		{
			pitch = start * std::clamp(16 - t, 0.0f, 1.0f);
			rate = i <= 16 * hz ? -start : 0;
		}
		if (i > 21 * hz)
		{
			pitch = deg2rad(90.0f) * std::min(t - 21, 1.0f);
			rate = i <= 22 * hz ? deg2rad(90.0f) : 0;
		}
		sensor.processMotionSample(dt, rate, 0, 0, 0, std::cos(pitch), -std::sin(pitch));
		auto sample = sensor.getMotionSample();
		correction += revise.correction(sample.getVPADAccMagnitude(), dt);
		Matrix raw;
		sample.getVPADAttitudeMatrix(raw.data());
		if (i == 2 * hz || i == 3 * hz)
		{
			ref.set(raw.data(), flat.data(), correction);
			ref.apply(raw.data(), correction);
			expect(raw, flat, 0.0001f);
		}
		if (i == 21 * hz || i == 25 * hz)
		{
			ref.apply(raw.data(), correction);
			expect(raw, i == 21 * hz ? flat : upright, 0.01f);
		}
	}
}

int main()
{
	for (int hz : {30, 60, 90})
		for (float start : {0.f, 75.f, 90.f})
			replay(start, hz);

	VPADDirectionReference ref;
	ref.set(upright.data(), turnRight.data(), 0);
	auto read = [&](Matrix m, double correction) {
		ref.apply(m.data(), correction);
		return m;
	};
	// A direction set while upright takes effect immediately. With gravity
	// correction disabled, outside its range, or before another sensor poll,
	// repeated game reads leave it exactly there.
	VPADAccRevise revise;
	revise.enabled = false;
	expect(read(upright, revise.correction(1, 5)), turnRight, 0.0001f);
	revise.enabled = true;
	expect(read(upright, revise.correction(2, 5)), turnRight, 0.0001f);
	// Once level, the requested quarter-turn heading is still there.
	expect(read(flat, revise.correction(1, 5)), turnRight, 0.0001f);
	constexpr Matrix upsideDown = {1, 0, 0, 0, -1, 0, 0, 0, -1};
	ref.set(upsideDown.data(), flat.data(), 0);
	expect(read(flat, revise.correction(1, 5)), flat, 0.0001f);
	puts("GamePad calibration: flat and upright poses, reset, heading and correction controls passed");
}
