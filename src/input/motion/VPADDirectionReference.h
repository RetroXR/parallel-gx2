#pragma once

#include <algorithm>
#include <cmath>

// VPAD samples its GamePad every 5 ms. Count the correction on the sensor
// clock so polling VPADRead more often cannot accelerate calibration.
struct VPADAccRevise
{
	bool enabled = true;
	float weight = 0.03f;
	float range = 0.4f;

	double correction(float magnitude, float seconds) const
	{
		if (!enabled || !(magnitude > 0 && std::abs(magnitude - 1.0f) <= range) || !(weight > 0))
			return 0;
		// Express repeated blending as an additive exponent. 40 already leaves
		// less than a float's precision even for a half turn.
		const double rate = weight < 1 ? -std::log1p(-double(weight)) : 40.0;
		return rate * seconds * 200.0;
	}
};

// Rows of a VPAD direction are device axes in world coordinates. A title
// requests D at pose A: A^T D is the change of world frame. Gravity can
// correct the tilt of that frame, but has no information about its heading.
class VPADDirectionReference
{
  public:
	void set(const float raw[9], const float requested[9], double correction)
	{
		m_set = true;
		m_start = correction;
		for (int i = 0; i < 3; ++i)
			for (int j = 0; j < 3; ++j)
				m_frame[3 * i + j] = raw[i] * requested[j] + raw[3 + i] * requested[3 + j] + raw[6 + i] * requested[6 + j];

		// Shortest rotation bringing the reference frame's up (row 1) to
		// world +Y. At exactly upside down any horizontal axis works.
		float x = m_frame[3], z = m_frame[5];
		float horizontal = std::hypot(x, z);
		m_tilt = std::atan2(horizontal, m_frame[4]);
		m_axisX = horizontal > 0.00001f ? -z / horizontal : 1.0f;
		m_axisZ = horizontal > 0.00001f ? x / horizontal : 0.0f;
	}

	void apply(float attitude[9], double correction) const
	{
		if (!m_set)
			return;
		const float angle = m_tilt * float(-std::expm1(-std::max(0.0, correction - m_start)));
		const float c = std::cos(angle), s = std::sin(angle);
		for (int row = 0; row < 9; row += 3)
		{
			float v[3];
			for (int j = 0; j < 3; ++j)
				v[j] = attitude[row] * m_frame[j] + attitude[row + 1] * m_frame[3 + j] + attitude[row + 2] * m_frame[6 + j];

			// Rotate each reported axis about the same horizontal axis.
			const float along = (m_axisX * v[0] + m_axisZ * v[2]) * (1.0f - c);
			attitude[row] = c * v[0] - s * m_axisZ * v[1] + m_axisX * along;
			attitude[row + 1] = c * v[1] + s * (m_axisZ * v[0] - m_axisX * v[2]);
			attitude[row + 2] = c * v[2] + s * m_axisX * v[1] + m_axisZ * along;
		}
	}

  private:
	bool m_set{};
	float m_frame[9]{};
	double m_start{};
	float m_tilt{}, m_axisX{}, m_axisZ{};
};
