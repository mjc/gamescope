/*
Copyright (c) 2023, 2025, Qualcomm Innovation Center, Inc. All rights reserved.

Redistribution and use in source and binary forms, with or without
modification, are permitted provided that the following conditions are met:

1. Redistributions of source code must retain the above copyright notice,
   this list of conditions and the following disclaimer.

2. Redistributions in binary form must reproduce the above copyright notice,
   this list of conditions and the following disclaimer in the documentation
   and/or other materials provided with the distribution.

3. Neither the name of the copyright holder nor the names of its contributors
   may be used to endorse or promote products derived from this software
   without specific prior written permission.

THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE
LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
POSSIBILITY OF SUCH DAMAGE.

SPDX-License-Identifier: BSD-3-Clause
*/

// Adapted from Qualcomm SGSR1, d926f074bcb9d714e179f1ce0fcb9ee2eeb5074e.
// sgsr/v1/include/glsl/sgsr1_shader_mobile.frag, with the departures noted below.

#ifdef SGSR_FP16
#define sgsr_float float16_t
#define sgsr_vec2 f16vec2
#define sgsr_vec4 f16vec4
#define SGSR_F float16_t
#define SGSR_V2 f16vec2
#define SGSR_V4 f16vec4
#else
#define sgsr_float mediump float
#define sgsr_vec2 mediump vec2
#define sgsr_vec4 mediump vec4
#define SGSR_F float
#define SGSR_V2 vec2
#define SGSR_V4 vec4
#endif

sgsr_float sgsrFastLanczos2(sgsr_float x)
{
	// The polynomial turns positive again past 4, the narrower kernel can reach it.
	x = min(x, SGSR_F(4.0));
	sgsr_float wA = x - SGSR_F(4.0);
	sgsr_float wB = x * wA - wA;
	wA *= wA;
	return wB * wA;
}
// Above the reference 0.55 to narrow the kernel, so far taps cannot outvote a lone dark texel.
const sgsr_float sgsrKernelWidth = SGSR_F(0.8);

// Outlier rejection fades in with tap distance, so the texel covering the pixel always votes.
sgsr_float sgsrWeight(sgsr_float dx, sgsr_float dy, sgsr_float g, sgsr_float std)
{
	sgsr_float d2 = (dx * dx) + (dy * dy);
	sgsr_float outlier = clamp(abs(g) * std, SGSR_F(0.0), SGSR_F(1.0)) * min(d2 * SGSR_F(0.5), SGSR_F(1.0));
	return sgsrFastLanczos2(d2 * sgsrKernelWidth + outlier);
}
// Clamped to its own nearest 2x2, so shared weights cannot pull a channel out of range.
sgsr_float sgsrChannel(sgsr_float w[12], sgsr_vec4 ud, sgsr_vec4 l, sgsr_vec4 r, sgsr_float invSum)
{
	sgsr_float acc = dot(SGSR_V4(w[0], w[1], w[2], w[3]), ud) + dot(SGSR_V4(w[4], w[5], w[6], w[7]), l) + dot(SGSR_V4(w[8], w[9], w[10], w[11]), r);
	sgsr_float lo = min(min(l.y, l.z), min(r.x, r.w));
	sgsr_float hi = max(max(l.y, l.z), max(r.x, r.w));
	return clamp(acc * invSum, lo, hi);
}
sgsr_float sgsrMean(sgsr_vec4 l, sgsr_vec4 r)
{
	return (l.y + l.z + r.x + r.w) * SGSR_F(0.25);
}

vec4 sampleSgsr1(sampler2D tex, vec2 uv)
{
	const sgsr_float edgeThreshold = SGSR_F(8.0 / 255.0);
	sgsr_vec4 color = SGSR_V4(textureLod(tex, uv, 0.0));

	vec2 size = vec2(textureSize(tex, 0));
	vec4 viewport = vec4(1.0 / size, size);
	{
		highp vec2 imgCoord = ((uv*viewport.zw)+vec2(-0.5,0.5));
		highp vec2 imgCoordPixel = floor(imgCoord);
		highp vec2 coord = (imgCoordPixel*viewport.xy);
		sgsr_vec2 pl = SGSR_V2(imgCoord+(-imgCoordPixel));
		sgsr_vec4 leftG = SGSR_V4(textureGather(tex,coord, 1));

		sgsr_float edgeVote = abs(leftG.z - leftG.y) + abs(color.g - leftG.y)  + abs(color.g - leftG.z) ;
		if(edgeVote > edgeThreshold)
		{
			// Red and blue wait on green's weights so twelve gathers are never live at once.
			highp vec2 leftCoord = coord;
			coord.x += viewport.x;
			highp vec2 rightCoord = coord + vec2(viewport.x, 0.0);
			highp vec2 upCoord = coord + vec2(0.0, -viewport.y);
			highp vec2 downCoord = coord + vec2(0.0, viewport.y);
			sgsr_vec4 rightG = SGSR_V4(textureGather(tex,rightCoord, 1));
			sgsr_vec4 upDownG;
			upDownG.xy = SGSR_V2(textureGather(tex,upCoord, 1).wz);
			upDownG.zw = SGSR_V2(textureGather(tex,downCoord, 1).yx);

			sgsr_float meanG = sgsrMean(leftG, rightG);
			leftG -= SGSR_V4(meanG); rightG -= SGSR_V4(meanG); upDownG -= SGSR_V4(meanG);

			sgsr_float sum = (((((abs(leftG.x)+abs(leftG.y))+abs(leftG.z))+abs(leftG.w))+(((abs(rightG.x)+abs(rightG.y))+abs(rightG.z))+abs(rightG.w)))+(((abs(upDownG.x)+abs(upDownG.y))+abs(upDownG.z))+abs(upDownG.w)));
			sgsr_float std = SGSR_F(2.181818)/sum;

			sgsr_float w[12];
			w[0]  = sgsrWeight(pl.x,              pl.y+SGSR_F(1.0), upDownG.x, std);
			w[1]  = sgsrWeight(pl.x-SGSR_F(1.0), pl.y+SGSR_F(1.0), upDownG.y, std);
			w[2]  = sgsrWeight(pl.x-SGSR_F(1.0), pl.y-SGSR_F(2.0), upDownG.z, std);
			w[3]  = sgsrWeight(pl.x,              pl.y-SGSR_F(2.0), upDownG.w, std);
			w[4]  = sgsrWeight(pl.x+SGSR_F(1.0), pl.y-SGSR_F(1.0), leftG.x, std);
			w[5]  = sgsrWeight(pl.x,              pl.y-SGSR_F(1.0), leftG.y, std);
			w[6]  = sgsrWeight(pl.x,              pl.y,             leftG.z, std);
			w[7]  = sgsrWeight(pl.x+SGSR_F(1.0), pl.y,             leftG.w, std);
			w[8]  = sgsrWeight(pl.x-SGSR_F(1.0), pl.y-SGSR_F(1.0), rightG.x, std);
			w[9]  = sgsrWeight(pl.x-SGSR_F(2.0), pl.y-SGSR_F(1.0), rightG.y, std);
			w[10] = sgsrWeight(pl.x-SGSR_F(2.0), pl.y,             rightG.z, std);
			w[11] = sgsrWeight(pl.x-SGSR_F(1.0), pl.y,             rightG.w, std);
			sgsr_float invSum = SGSR_F(1.0) / (((w[0]+w[1])+(w[2]+w[3]))+((w[4]+w[5])+(w[6]+w[7]))+((w[8]+w[9])+(w[10]+w[11])));

			// Green is centered on its mean, so its clamp window is centered too.
			color.g = meanG + sgsrChannel(w, upDownG, leftG, rightG, invSum);
			{
				sgsr_vec4 l = SGSR_V4(textureGather(tex,leftCoord, 0));
				sgsr_vec4 r = SGSR_V4(textureGather(tex,rightCoord, 0));
				sgsr_vec4 ud;
				ud.xy = SGSR_V2(textureGather(tex,upCoord, 0).wz);
				ud.zw = SGSR_V2(textureGather(tex,downCoord, 0).yx);
				color.r = sgsrChannel(w, ud, l, r, invSum);
			}
			{
				sgsr_vec4 l = SGSR_V4(textureGather(tex,leftCoord, 2));
				sgsr_vec4 r = SGSR_V4(textureGather(tex,rightCoord, 2));
				sgsr_vec4 ud;
				ud.xy = SGSR_V2(textureGather(tex,upCoord, 2).wz);
				ud.zw = SGSR_V2(textureGather(tex,downCoord, 2).yx);
				color.b = sgsrChannel(w, ud, l, r, invSum);
			}
		}
	}

	return vec4(color);
}
