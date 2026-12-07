//----------------------------------------------------------
//
//	AtariAudio 1.31
//	Small & accurate ATARI-ST audio emulation
//	by Arnaud Carré aka Leonard/Oxygene (@leonard_coder)
//
//----------------------------------------------------------
#include <assert.h>
#include "ym2149c.h"
#include "ym2149_tables.h"

static uint32_t sRndSeed = 1;
// this rnd func is only used at init time to randomize the square oscillator state
// (it's *not* the ym2149 noise RNG)
uint16_t stdLibRand()
{
	sRndSeed = sRndSeed*214013+2531011;
	return uint16_t((sRndSeed >> 16) & 0x7fff);
}

void	Ym2149c::Reset(uint32_t hostReplayRate, uint32_t ymClock, bool predictibleYm2149State)
{

	if (predictibleYm2149State)
		m_toneEdges = 0;
	else
		m_toneEdges = (stdLibRand()&((1<<10)|(1<<5)|(1<<0)))*0x1f;		// YM internal edge state are un-predictable

	for (int v = 0; v < 3; v++)
	{
		m_toneCounter[v] = 0;
		m_tonePeriod[v] = 0;
		m_edgeNeedReset[v] = false;
	}
	m_envCounter = 0;
	m_noiseCounter = 0;
	m_envPeriod = 0;
	m_noisePeriod = 0;
	m_currentNoiseMask = ~0;
	m_zeroPeriodMask = 0x7fff;
	m_fixedLevels = m_envelopeVoices = 0;

	MuteVoices(0);	// do not mute anything
	m_insideTimerIrq = false;
	m_hostReplayRate = hostReplayRate;
	// operate at original YM freq divided by 8 (so 250Khz, as nothing runs faster in the chip)
	m_ymClockOneEighth = ymClock/8;
	m_fullTicks = hostReplayRate ? m_ymClockOneEighth / hostReplayRate : 0;
	m_partialTick = hostReplayRate ? m_ymClockOneEighth % hostReplayRate : 0;
    for (unsigned voice = 0; voice < 3; ++voice)
        for (unsigned level = 0; level < 32; ++level)
            m_paulaLevels[voice][level] = int(s_ym2149RecordedMixTable[level << (5 * voice)])
                                      - int(s_ym2149RecordedMixTable[0]);
    for (unsigned ticks = 1; ticks < 256; ++ticks)
        m_paulaReciprocal[ticks] = 65536u / ticks;
	m_noiseRndRack = 1;
	m_noiseHalf = 0;
	for (int r=0;r<14;r++)
		WriteReg(r, (7==r)?0x3f:0);
	m_selectedReg = 0;
	m_innerCycle = 0;
	m_envPos = 0;
	m_currentVisualLevels = 0;
	m_dcAdjustPos = 0;
	m_dcAdjustSum = 0;
	for (int i=0;i<1<<kDcAdjustHistoryBit;i++)
		m_dcAdjustBuffer[i] = 0;
}

void	Ym2149c::WritePort(uint8_t port, uint8_t value)
{
	if (port & 2)
		WriteReg(m_selectedReg, value);
	else
		m_selectedReg = value;
}

void	Ym2149c::WriteReg(int reg, uint8_t value)
{
	if ((unsigned int)reg < 14)
	{
		static const uint8_t regMask[14] = { 0xff,0x0f,0xff,0x0f,0xff,0x0f,0x1f,0x3f,0x1f,0x1f,0x1f,0xff,0xff,0x0f };
		m_regs[reg] = value & regMask[reg];

		switch (reg)
		{
		case 0:
		case 1:
		case 2:
		case 3:
		case 4:
		case 5:
		{
			const int voice = reg >> 1;
			m_tonePeriod[voice] = (m_regs[voice * 2 + 1] << 8) | m_regs[voice * 2];
/*
			// when period change and counter is above, counter will restart at next YM cycle
			// but there is some delay if you do that on 3 voices using CPU. Simulate this delay
			// with empirical offset
			if (m_toneCounter[voice] >= m_tonePeriod[voice])
				m_toneCounter[voice] = voice * 8;
*/
			const unsigned mask = 31u << (5 * voice);
            m_zeroPeriodMask = (m_zeroPeriodMask & ~mask) |
                (m_tonePeriod[voice] == 0 ? mask : 0);
            if (m_tonePeriod[voice] <= 1)
			{
				if (m_insideTimerIrq)
					m_edgeNeedReset[voice] = true;
			}
			break;
		}
		case 6:
			m_noisePeriod = m_regs[6];
			break;
		case 7:
		{
			static const uint32_t masks[8] = { 0x0000,0x001f,0x03e0,0x03ff,0x7c00,0x7c1f,0x7fe0,0x7fff };
			m_toneMask = masks[value & 0x7];
			m_noiseMask = masks[(value >> 3) & 0x7];
		}
			break;
        case 8:
        case 9:
        case 10:
        {
            const unsigned shift = 5 * (reg - 8);
            const unsigned mask = 31u << shift;
            const unsigned level = m_regs[reg];
            m_fixedLevels &= ~mask;
            m_envelopeVoices &= ~(1u << shift);
            if (level & 16) m_envelopeVoices |= 1u << shift;
            else m_fixedLevels |= ((level << 1) | 1) << shift;
            break;
        }
		case 11:
		case 12:
			m_envPeriod = (m_regs[12] << 8) | m_regs[11];
			break;
		case 13:
		{
			static const uint8_t shapeToEnv[16] = { 0,0,0,0,1,1,1,1,2,3,4,5,6,7,8,9 };
			m_pCurrentEnv = s_envData + (shapeToEnv[m_regs[13]] * 32 * 4);
			m_envPos = -64;
			m_envCounter = 0;
			break;
		}
		default:
			break;
		}
	}
}

uint8_t Ym2149c::ReadPort(uint8_t port) const
{
	if (0 == (port & 2))
		return m_regs[m_selectedReg];
	return ~0;
}

int16_t	Ym2149c::dcAdjust(int16_t v)
{
	m_dcAdjustSum -= m_dcAdjustBuffer[m_dcAdjustPos];
	m_dcAdjustSum += v;
	m_dcAdjustBuffer[m_dcAdjustPos] = v;
	m_dcAdjustPos++;
	m_dcAdjustPos &= (1 << kDcAdjustHistoryBit) - 1;
	int32_t ov = int32_t(v) - int32_t(m_dcAdjustSum >> kDcAdjustHistoryBit);
	// max amplitude is 15bits (not 16) so dc adjuster should never overshoot
	return int16_t(ov);
}

// Tick internal YM2149 state machine at 250Khz ( 2Mhz/8 )
inline unsigned Ym2149c::Tick()
{

	// three voices at same time
	const uint32_t vmask = ((m_toneEdges | m_toneMask) & (m_currentNoiseMask | m_noiseMask)) | m_zeroPeriodMask;

	// update internal state
	for (int v = 0; v < 3; v++)
	{
		m_toneCounter[v]++;
		if (m_toneCounter[v] >= m_tonePeriod[v])
		{
			m_toneEdges ^= 0x1f<<(v*5);
			m_toneCounter[v] = 0;
		}

	}

	m_envCounter++;
	if ( m_envCounter >= m_envPeriod )
	{
		m_envPos++;
		if (m_envPos > 0)
			m_envPos &= 63;
		m_envCounter = 0;
	}

	// noise state machine is running half speed
	m_noiseHalf ^= 1;
	if (m_noiseHalf)
	{
		// noise
		m_noiseCounter++;
		if (m_noiseCounter >= m_noisePeriod)
		{
			m_currentNoiseMask = ((m_noiseRndRack ^ (m_noiseRndRack >> 2))&1) ? ~0 : 0;
			m_noiseRndRack = (m_noiseRndRack >> 1) | ((m_currentNoiseMask&1) << 16);
			m_noiseCounter = 0;
		}
	}

    unsigned levels = m_fixedLevels;
    if (m_envelopeVoices)
        levels |= m_pCurrentEnv[m_envPos + 64] * m_envelopeVoices;
    levels &= vmask;
	assert(levels < 0x8000);

	levels &= m_enableMask;		// ability to artificially mute some voices

	return levels;
}

void Ym2149c::MuteVoices(uint32_t muteMask)
{
	m_enableMask = 0;
	for (int i = 0; i < 3; i++)
		m_enableMask |= muteMask&(1 << i) ? 0 : 31 << (i * 5);
}

// called at host replay rate ( like 48Khz )
// internally update YM chip state machine at 250Khz and average output for each host sample
static inline int8_t paulaSample(int sum, unsigned ticks, unsigned reciprocal)
{
    // Truncating magnitude by 128 first gives the same integer result.
    const unsigned magnitude = unsigned(sum < 0 ? -sum : sum) >> 7;
    unsigned pcm;
    if (reciprocal && magnitude < 65536) {
        pcm = (magnitude * reciprocal) >> 16;
        // The rounded-down reciprocal can underestimate by one.
        pcm += magnitude - pcm * ticks >= ticks;
    } else {
        pcm = magnitude / ticks;
    }
    if (sum < 0) return pcm >= 128 ? -128 : -int(pcm);
    return pcm > 127 ? 127 : pcm;
}

void Ym2149c::AccumulateToneRuns(unsigned ticks, int (&sums)[3])
{
    // Noise is inaudible and no voice uses the envelope on this path.
    // Keep both generators in phase for later YM register writes.
    const unsigned noiseTicks = (ticks + (m_noiseHalf == 0)) >> 1;
    if (noiseTicks) {
        const unsigned feedback = (m_noiseRndRack ^ (m_noiseRndRack >> 2)) &
                                  ((1u << noiseTicks) - 1);
        m_noiseRndRack = (m_noiseRndRack >> noiseTicks) | (feedback << (17 - noiseTicks));
        m_currentNoiseMask = (feedback >> (noiseTicks - 1)) ? ~0u : 0;
        m_noiseCounter = 0;
    }
    m_noiseHalf ^= ticks & 1;
    m_envCounter = 0;
    m_envPos += int(ticks);
    if (m_envPos > 0) m_envPos &= 63;

    unsigned finalLevels = 0;
    const unsigned fixed = m_fixedLevels & m_enableMask;
    // A tone edge affects the next tick's output, after the current run ends.
    for (unsigned voice = 0; voice < 3; ++voice) {
        const unsigned shift = voice * 5;
        const unsigned mask = 31u << shift;
        const unsigned period = m_tonePeriod[voice];
        const unsigned level = (fixed >> shift) & 31;
        unsigned counter = m_toneCounter[voice];
        bool edge = (m_toneEdges & mask) != 0;
        bool audible;
        int sum = 0;

        if (!period) {
            edge ^= (ticks & 1) != 0;
            counter = 0;
            audible = true;
            sum = m_paulaLevels[voice][level] * int(ticks);
        } else {
            const bool toneDisabled = (m_toneMask & mask) != 0;
            unsigned left = ticks;
            do {
                const unsigned untilEdge = counter < period ? period - counter : 1;
                const unsigned run = left < untilEdge ? left : untilEdge;
                audible = edge || toneDisabled;
                if (audible) sum += m_paulaLevels[voice][level] * int(run);
                left -= run;
                counter += run;
                if (run == untilEdge) {
                    edge = !edge;
                    counter = 0;
                }
            } while (left);
        }
        m_toneCounter[voice] = counter;
        m_toneEdges = (m_toneEdges & ~mask) | (edge ? mask : 0);
        sums[voice] = sum;
        if (audible) finalLevels |= level << shift;
    }
    m_currentVisualLevels = uint16_t(finalLevels);
}

int16_t Ym2149c::ComputeNextSample(int8_t* voices)
{
    unsigned levels;
    if (voices) {
        const unsigned rate = m_hostReplayRate;
        if (m_fullTicks && m_fullTicks < 29 && m_innerCycle < rate &&
            !m_envelopeVoices && m_envPeriod <= 1 && m_noisePeriod <= 1 &&
            ((m_noiseMask | m_zeroPeriodMask | ~m_enableMask) & 0x7fff) == 0x7fff) {
            const bool extra = m_innerCycle < m_partialTick;
            const unsigned ticks = m_fullTicks + extra;
            m_innerCycle += (extra ? rate : 0) - m_partialTick;
            int sums[3];
            AccumulateToneRuns(ticks, sums);
            const unsigned reciprocal = m_paulaReciprocal[ticks];
            voices[0] = paulaSample(sums[0], ticks, reciprocal);
            voices[1] = paulaSample(sums[1], ticks, reciprocal);
            voices[2] = paulaSample(sums[2], ticks, reciprocal);
            return 0;
        }
        int a = 0, b = 0, c = 0;
        unsigned ticks = 0;
        do {
            levels = Tick();
            a += m_paulaLevels[0][levels & 31];
            b += m_paulaLevels[1][(levels >> 5) & 31];
            c += m_paulaLevels[2][levels >> 10];
            ++ticks;
            m_innerCycle += m_hostReplayRate;
        } while (m_innerCycle < m_ymClockOneEighth);
        m_innerCycle -= m_ymClockOneEighth;
        m_currentVisualLevels = uint16_t(levels);
        const unsigned reciprocal = ticks < 256 ? m_paulaReciprocal[ticks] : 0;
        voices[0] = paulaSample(a, ticks, reciprocal);
        voices[1] = paulaSample(b, ticks, reciprocal);
        voices[2] = paulaSample(c, ticks, reciprocal);
        return 0;
    }

    int acc = 0, count = 0;
    do {
        levels = Tick();
        acc += s_ym2149RecordedMixTable[levels];
        ++count;
        m_innerCycle += m_hostReplayRate;
    } while (m_innerCycle < m_ymClockOneEighth);
    m_innerCycle -= m_ymClockOneEighth;
    m_currentVisualLevels = uint16_t(levels);
    return dcAdjust(acc / count);
}


#define	k15toS8(a)	((((a*127)>>15)+63)^0x80)	// signed 8bits value for oscillators viewing display per voice
static const uint32_t	s_ViewVolTab[16*2] =
{
	k15toS8(152),k15toS8(181),k15toS8(215),k15toS8(255),
	k15toS8(304),k15toS8(362),k15toS8(430),k15toS8(511),
	k15toS8(608),k15toS8(724),k15toS8(861),k15toS8(1023),
	k15toS8(1217),k15toS8(1448),k15toS8(1722),k15toS8(2047),
	k15toS8(2435),k15toS8(2896),k15toS8(3444),k15toS8(4095),
	k15toS8(4870),k15toS8(5792),k15toS8(6888),k15toS8(8191),
	k15toS8(9741),k15toS8(11584),k15toS8(13776),k15toS8(16383),
	k15toS8(19483),k15toS8(23169),k15toS8(27553),k15toS8(32767)
};

uint32_t Ym2149c::ComputeCurrentVisualLevels() const
{
	const unsigned int indexA = (m_currentVisualLevels >> 0) & 31;
	const unsigned int indexB = (m_currentVisualLevels >> 5) & 31;
	const unsigned int indexC = (m_currentVisualLevels >> 10) & 31;
	uint32_t visualLevels = (s_ViewVolTab[indexA] << 0) | (s_ViewVolTab[indexB] << 8) | (s_ViewVolTab[indexC] << 16);
	return visualLevels;
}

void	Ym2149c::InsideTimerIrq(bool inside)
{
	if (!inside)
	{
		// when exiting timer IRQ code, do any pending edge reset ( "square-sync" modern fx )
		for (int v = 0; v < 3; v++)
		{
			if (m_edgeNeedReset[v])
			{
				m_toneEdges ^= 0x1f<<(v*5);
				m_toneCounter[v] = 0;
				m_edgeNeedReset[v] = false;
			}
		}
	}
	m_insideTimerIrq = inside;
}
