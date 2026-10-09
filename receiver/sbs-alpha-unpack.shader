// ============================================================================
//  SBS Alpha Unpack  -  obs-shaderfilter "User-defined shader"
// ============================================================================
//
//  Unpacks a side-by-side alpha-packed video stream for use with OBS Browser
//  Source (or any OBS source showing the packed stream).
//
//  WIRE CONVENTION IT EXPECTS (see receiver/README.md for the full contract):
//
//      encoded frame = 2W x H
//      +---------------------------+---------------------------+
//      |  LEFT half:  colour       |  RIGHT half: alpha mask   |
//      |  STRAIGHT alpha           |  greyscale, R=G=B=Y       |
//      +---------------------------+---------------------------+
//
//  The colour half is STRAIGHT (unassociated) alpha. The publisher normalizes:
//  it detects whether the Spout sender is premultiplied and un-premultiplies
//  only when needed, so this shader does no colour maths by default. Measured
//  with spout_record: Warudo already sends straight alpha.
//
//  Output is STRAIGHT (unassociated) alpha, which is what OBS shaderfilter
//  expects: it re-premultiplies for OBS on the way out by default. Do NOT add
//  "#define USE_PM_ALPHA 1" - that disables the plugin's internal correction
//  and would double-correct.
//
//  This is a .shader file (pixel shader only). Do NOT load it with
//  "Use Effect File (.effect)" enabled - it contains no vertex shader,
//  because the plugin wraps it with the standard one.
//
//  FILTER ORDER:  Browser Source  ->  [this shader]  ->  crop to left half.
//  Crop the left half afterwards (OBS Transform: hold Alt and drag an edge),
//  because a shader filter cannot change a source's dimensions.
//
// ============================================================================

uniform string notes<
    string widget_type = "info";
> = "Unpacks side-by-side alpha packing. Left half = straight (unassociated) colour, right half = greyscale alpha. Crop to the left half after this filter. Use Debug view to verify alignment.";

// Fraction of the frame width where colour ends and alpha begins.
// 0.5 is correct for a true 2W x H packed frame. Nudge only if the video
// does not exactly fill the browser source.
uniform float split_point<
    string label = "Split point";
    string widget_type = "slider";
    float minimum = 0.40;
    float maximum = 0.60;
    float step = 0.0005;
> = 0.5;

// Leave OFF if your browser expands limited-range video to full range on
// decode (the usual case for a correctly tagged H.264/HEVC stream).
// Turn ON if the transparent area of the mask reads as grey rather than black
// in the "Alpha mask only" debug view.
uniform bool limited_range<
    string label = "Expand limited-range alpha";
> = false;

// The publisher normalizes the packed colour to STRAIGHT (unassociated) alpha,
// so this must stay OFF for a normal packed stream. It remains as an escape
// hatch for a stream produced before that normalization existed: reading a
// premultiplied colour half as straight shows up as dark, muddy edges.
// Measured with spout_record: Warudo sends straight alpha already.
uniform bool unmultiply<
    string label = "Un-premultiply colour (pre-normalization streams only)";
> = false;

uniform float alpha_gain<
    string label = "Alpha gain";
    string widget_type = "slider";
    float minimum = 0.0;
    float maximum = 4.0;
    float step = 0.01;
> = 1.0;

uniform float alpha_lift<
    string label = "Alpha lift";
    string widget_type = "slider";
    float minimum = -1.0;
    float maximum = 1.0;
    float step = 0.005;
> = 0.0;

// Blank the right half so the unused half of the source is fully transparent.
uniform bool blank_right_half<
    string label = "Blank right half";
> = true;

uniform int debug_view<
    string label = "Debug view";
    string widget_type = "select";
    int option_0_value = 0;
    string option_0_label = "Normal";
    int option_1_value = 1;
    string option_1_label = "Alpha mask only";
    int option_2_value = 2;
    string option_2_label = "Colour half raw (as transmitted)";
> = 0;


float4 mainImage(VertData v_in) : TARGET
{
	float2 uv = v_in.uv;

	// Keep the split away from the extremes so the maths stays sane.
	float split = clamp(split_point, 0.05, 0.95);
	bool in_colour_half = (uv.x < split);

	// A shader filter must render the whole source. Pixels in the right half
	// are either blanked (normal use) or filled with a repeat of the colour
	// half (debug views) so the result is visible without cropping first.
	if (!in_colour_half && blank_right_half && debug_view == 0) {
		return float4(0.0, 0.0, 0.0, 0.0);
	}

	float x = in_colour_half
		? uv.x
		: ((uv.x - split) / max(1.0 - split, 0.00001)) * split;

	float half_texel = uv_pixel_interval.x * 0.5;

	// Keep the colour sample fully inside the colour half. Without this clamp,
	// a linear filter at the split blends in the mask's first column - usually
	// transparent - which darkens the last visible column of the cropped image.
	float colour_x = min(x, split - half_texel);

	// Colour from the left half. This is straight (unassociated) alpha, already
	// normalised by the publisher, so no colour maths is applied below unless
	// the legacy "Un-premultiply colour" toggle is switched on.
	float3 colour = image.Sample(textureSampler, float2(colour_x, uv.y)).rgb;

	// Alpha from the right half, half a texel in so the sample lands on a texel
	// centre instead of blending across the split.
	float mask = image.Sample(textureSampler, float2(x + split + half_texel, uv.y)).r;

	if (debug_view == 2) {
		return float4(colour, 1.0);
	}

	if (limited_range) {
		// 16..235 -> 0..1
		mask = (mask - 16.0 / 255.0) * (255.0 / 219.0);
	}

	float alpha = saturate(mask * alpha_gain + alpha_lift);

	if (debug_view == 1) {
		return float4(alpha, alpha, alpha, 1.0);
	}

	if (alpha <= 0.0) {
		return float4(0.0, 0.0, 0.0, 0.0);
	}

	float3 rgb = colour;
	if (unmultiply) {
		// Guard with max() rather than a ternary so no Inf is ever produced.
		rgb = rgb / max(alpha, 1.0 / 255.0);
	}

	return float4(saturate(rgb), alpha);
}
