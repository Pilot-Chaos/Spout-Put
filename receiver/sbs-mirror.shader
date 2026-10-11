// ============================================================================
//  SBS Mirror  -  horizontal mirror for an unpacked SBS alpha stream
// ============================================================================
//
//  Second-pass companion to receiver/sbs-alpha-unpack.shader. Add it as another
//  "User-defined shader" filter on the same source, AFTER the unpack filter and
//  BEFORE the crop:
//
//      Browser Source  ->  SBS Alpha Unpack  ->  [this shader]  ->  crop
//
//  A shader filter cannot change a source's dimensions, so this pass still sees
//  the unpack filter's 2W x H layout: the image in the left half, the right half
//  left transparent by "Blank right half". It mirrors the LEFT half in place and
//  passes the rest of the frame through untouched, so the crop after it still
//  lands on the image. Mirroring the whole 2W frame would move the image into the
//  right half and the crop would show the blank half instead.
//
//  Because of that, this filter must run BEFORE any Crop/Pad filter, not after
//  one: given an already-cropped W x H input there is nothing left to tell the
//  image from the rest of the frame.
//
//  Set "Split point" to the same value as the unpack filter's own Split point.
//
//  This pass does no colour maths: the sampled RGBA is returned unchanged, so it
//  is indifferent to whether the plugin handed it straight or premultiplied data
//  and cannot double-correct anything. Keep "Use Effect File (.effect)" disabled;
//  like the unpack shader this is a pixel shader only.
//
// ============================================================================

// Where the image half ends. Must match the unpack filter's split point.
uniform float split_point<
    string label = "Split point (match the unpack filter)";
    string widget_type = "slider";
    float minimum = 0.40;
    float maximum = 0.60;
    float step = 0.0005;
> = 0.5;

// Uncheck to bypass the mirror without removing the filter.
uniform bool mirror<
    string label = "Mirror horizontally";
> = true;


float4 mainImage(VertData v_in) : TARGET
{
	float2 uv = v_in.uv;

	// Keep the split away from the extremes so the maths stays sane.
	float split = clamp(split_point, 0.05, 0.95);

	// Right half (transparent, normally) and the bypass case pass straight
	// through: no sample maths, so nothing can shift or fade there.
	if (!mirror || uv.x >= split) {
		return image.Sample(textureSampler, uv);
	}

	float half_texel = uv_pixel_interval.x * 0.5;

	// Mirror inside the left half. The min() is the unpack shader's own seam
	// guard: at uv.x == 0 the mirrored sample lands exactly on the split, where a
	// linear filter would blend in the transparent first column of the right half
	// and darken the last visible column of the mirrored image.
	float x = min(split - uv.x, split - half_texel);

	return image.Sample(textureSampler, float2(x, uv.y));
}
