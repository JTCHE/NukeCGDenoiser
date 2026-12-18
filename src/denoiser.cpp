// Copyright (c) 2021-2026 Mateusz Wojt

#include "denoiser.h"

#include "core/aov_patterns.h"
#include "core/channel_io.h"
#include "core/stage_timer.h"
#include "core/limits.h"
#include "core/oidn_device.h"
#include "core/temporal.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

#include <algorithm>
#include <cmath>
#include <iostream>
#include <set>
#include <string>
#include <vector>

using namespace denoiser;

// The denoiser library. OptiX stays in the list on builds without it, so scripts
// move between machines; it falls back to OIDN on the GPU there.
static const char *const _denoiserNames[] = {"OIDN", "OptiX", 0};
static constexpr int kDenoiserOidn = 0;
static constexpr int kDenoiserOptix = 1;

// Where OIDN runs. GPU = CUDA on Windows and Linux, Metal on macOS.
static const char *const _computeDeviceNames[] = {"CPU", "GPU", 0};
static constexpr int kComputeCpu = 0;
#ifdef __APPLE__
static constexpr int kGpuDeviceType = 2; // device::name(2) == "Metal"
#else
static constexpr int kGpuDeviceType = 1; // device::name(1) == "CUDA"
#endif

// Scripts saved before the split have one "device" knob: CPU, CUDA, Metal or OptiX.
// Nuke runs this Tcl with the saved word in $value; it sets the two knobs that
// give the same behaviour. The old knob is no longer saved.
static const char *const kLegacyDeviceScript =
	"if {\"$value\" == \"OptiX\"} {knob this.denoiser OptiX; knob this.compute_device GPU} "
	"elseif {\"$value\" == \"CPU\"} {knob this.denoiser OIDN; knob this.compute_device CPU} "
	"else {knob this.denoiser OIDN; knob this.compute_device GPU}";

static const char *const _qualityNames[] = {
	"Balanced",
	"High",
	0};

static const oidn::Quality _qualityValues[] = {
	oidn::Quality::Balanced,
	oidn::Quality::High,
};
static constexpr int kNumQualities = (int)(sizeof(_qualityValues) / sizeof(_qualityValues[0]));

#ifdef _WIN32
// DllMain: bring the device lock up before any plugin callback can run.
BOOL WINAPI DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID lpvReserved)
{
	switch (fdwReason)
	{
	case DLL_PROCESS_ATTACH:
		device::initLock();
		break;
	case DLL_PROCESS_DETACH:
		device::destroyLock();
		break;
	default:
		break;
	}
	return TRUE;
}
#endif

DenoiserIop::DenoiserIop(Node *node) : PlanarIop(node)
{
	m_bHDR = true;
	m_bAffinity = false;
	m_bCleanAux = false;
	m_numRuns = 1;
	m_denoiser = kDenoiserOidn;
	m_computeDevice = kComputeCpu;
	m_numThreads = 0;
	m_maxMem = 0.f;
	m_quality = 0; // Balanced

	m_bTemporal = false;
	m_bFlipV = false;
	m_temporalRadius = kMinTemporalRadius;
	m_temporalStrength = 1.f;
	m_mvScale = 1.f;
	m_bOptixNativeTemporal = false;

	m_beautyChannels = Mask_RGB;
	m_albedoChannels = ChannelSet();
	m_normalChannels = ChannelSet();
	m_motionChannels = ChannelSet();
	m_albedoUserSet = false;
	m_normalUserSet = false;
	m_motionUserSet = false;
	m_autoDetecting = false;
}

// ---------------------------------------------------------------------------
// Temporal input plumbing
// ---------------------------------------------------------------------------

int DenoiserIop::temporalRadius() const
{
	return std::clamp(m_temporalRadius, kMinTemporalRadius, kMaxTemporalRadius);
}

bool DenoiserIop::temporalActive() const
{
	// A motion layer with fewer than a u and a v has nothing to warp with, so
	// temporal degrades to spatial-only rather than erroring out.
	return m_bTemporal && (int)m_motionChannels.size() >= kMinMotionChannels;
}

// Split offset 0 is deliberately the current frame, so every plain `input(0)`
// call site keeps reading frame t. Offsets 1..N are +1..+N, N+1..2N are -1..-N.
static int offsetToDelta(int offset, int radius)
{
	if (offset <= 0)
		return 0;
	if (offset <= radius)
		return offset;
	return -(offset - radius);
}

// Keyed on the temporal toggle alone, not temporalActive(): the motion layer knob
// is not EARLY_STORE so split_input() cannot see it. Allocating splits that go
// unused is free; getting the count wrong is not.
int DenoiserIop::split_input(int n) const
{
	if (n == 0 && m_bTemporal)
		return 1 + 2 * temporalRadius();
	return 1;
}

const OutputContext &DenoiserIop::inputContext(int n, int offset, OutputContext &ctx) const
{
	ctx = outputContext();
	if (n == 0 && m_bTemporal)
		ctx.setFrame(ctx.frame() + offsetToDelta(offset, temporalRadius()));
	return ctx;
}

// Keep the upstream node's UI on the current frame rather than an offset one.
const OutputContext *DenoiserIop::inputUIContext(int, int) const
{
	return &outputContext();
}

int DenoiserIop::availableSplits() const
{
	// split_input() is what we *want*; inputs() is what Nuke actually allocated
	// when the graph was last built. Changing the radius knob does not
	// necessarily rebuild the input array, so the two can disagree and only the
	// smaller of them is safe to index. Input 0's splits start at index 0.
	return std::min(split_input(0), inputs());
}

Op *DenoiserIop::neighbourInput(int offset) const
{
	if (offset < 0 || offset >= availableSplits())
		return nullptr;
	return input(0, offset);
}

bool DenoiserIop::neighbourInSequence(int delta) const
{
	Iop *source = dynamic_cast<Iop *>(input(0));
	if (!source)
		return false;
	const int frame = (int)std::floor(outputContext().frame()) + delta;
	return frame >= source->info().first_frame() && frame <= source->info().last_frame();
}

// ---------------------------------------------------------------------------
// Knobs
// ---------------------------------------------------------------------------

void DenoiserIop::knobs(Knob_Callback f)
{
	Enumeration_knob(f, &m_denoiser, _denoiserNames, "denoiser", "Denoiser");
	Tooltip(f,
			"OIDN: Intel Open Image Denoise, on the CPU or the GPU\n"
			"OptiX: NVIDIA's AI denoiser, shipped in the NVIDIA driver. Always runs on the GPU. "
			"Tiles the image when it does not fit in GPU memory (Memory limit = its budget). "
			"Quality and prefilter do not apply. Without OptiX, OIDN on the GPU is used");
	Enumeration_knob(f, &m_computeDevice, _computeDeviceNames, "compute_device", "Device");
	Tooltip(f,
			"Where OIDN runs. OptiX always uses the GPU.\n"
			"CPU: any machine\n"
#ifdef __APPLE__
			"GPU: Apple GPU via Metal. If it is not available: CUDA, then CPU"
#else
			"GPU: NVIDIA GPU via CUDA (driver 522.06+). If it is not available, CPU is used"
#endif
			);
	ClearFlags(f, Knob::STARTLINE);
	Obsolete_knob(f, "device", kLegacyDeviceScript);

	Enumeration_knob(f, &m_quality, _qualityNames, "quality", "Quality");
	Tooltip(f,
			"Balanced: balanced quality/performance — good default\n"
			"High: highest quality — use for final renders");

	Bool_knob(f, &m_bHDR, "hdr", "HDR");
	Tooltip(f, "Turn on if input image is high-dynamic range");
	SetFlags(f, Knob::STARTLINE);

	Bool_knob(f, &m_bAffinity, "affinity", "Enable thread affinity");
	Tooltip(f, "Enables thread affinitization (pinning software threads to hardware threads)\n"
			   "if it is necessary for achieving optimal performance");

	Float_knob(f, &m_maxMem, "maxmem", "Memory limit (MB)");
	Tooltip(f, "Limit the memory usage below the specified amount in megabytes.\n"
			   "0 = no memory limit.");

	Int_knob(f, &m_numRuns, "num_runs", "Number of runs");
	Tooltip(f, "Number of times the image will be fed into the denoise filter.");

	Divider(f, "Layers");

	Input_ChannelSet_knob(f, &m_beautyChannels, 0, "beauty_layer", "Beauty layer");
	Tooltip(f, "Which layer from the input to denoise.\n"
			   "Select the RGB channels of your beauty or render pass.");

	Input_ChannelSet_knob(f, &m_albedoChannels, 0, "albedo_layer", "Albedo layer");
	Tooltip(f, "Albedo / diffuse layer for auxiliary-guided denoising.\n"
			   "Select from the beauty input when no albedo input is connected.\n"
			   "Auto-detected from common renderer AOV names (Arnold, Cycles, Karma, "
			   "V-Ray, Redshift, RenderMan, Corona, ...) when this input's layers change.\n"
			   "Set to 'none' to run without albedo guidance.");

	Input_ChannelSet_knob(f, &m_normalChannels, 0, "normal_layer", "Normal layer");
	Tooltip(f, "World-space normal layer for auxiliary-guided denoising.\n"
			   "Select from the beauty input when no normal input is connected.\n"
			   "Auto-detected from common renderer AOV names (Arnold, Cycles, Karma, "
			   "V-Ray, Redshift, RenderMan, Corona, ...) when this input's layers change.\n"
			   "Set to 'none' to run without normal guidance.");

	Bool_knob(f, &m_bCleanAux, "prefilter_aux", "Prefilter Auxiliary Passes");
	Tooltip(f, "When enabled, OIDN will denoise your albedo and normal passes before using "
			   "them to guide beauty denoising. Use this when your auxiliary passes are noisy "
			   "(e.g. from a low sample count render).\n"
			   "Disable if your auxiliary passes are already clean for higher quality output.");
	SetFlags(f, Knob::STARTLINE);

	Divider(f, "Temporal");

	Bool_knob(f, &m_bTemporal, "temporal", "Temporal denoising");
	Tooltip(f, "Reproject neighbouring frames onto the current one using the motion vector "
			   "pass, then denoise the combined result. Removes the frame-to-frame flicker "
			   "that spatial-only denoising leaves behind.\n\n"
			   "Requires a motion vector layer. Costs one extra fetch of the input per frame "
			   "in the window.");
	// EARLY_STORE: split_input() runs before ordinary knob storage, so without this
	// it sees the constructor default and never allocates the extra frame inputs.
	SetFlags(f, Knob::STARTLINE | Knob::EARLY_STORE);

	Input_ChannelSet_knob(f, &m_motionChannels, 0, "motion_layer", "Motion layer");
	Tooltip(f, "Motion vector layer used to warp neighbouring frames.\n\n"
			   "4+ channels are read as forward u/v then backward u/v. 2 or 3 channels are "
			   "read as forward only, and the backward direction is approximated as its "
			   "negation.\n\n"
			   "Set to 'none' to disable temporal denoising.");

	Bool_knob(f, &m_albedoUserSet, "albedo_layer_user_set", "");
	SetFlags(f, Knob::INVISIBLE);
	Bool_knob(f, &m_normalUserSet, "normal_layer_user_set", "");
	SetFlags(f, Knob::INVISIBLE);
	Bool_knob(f, &m_motionUserSet, "motion_layer_user_set", "");
	SetFlags(f, Knob::INVISIBLE);

	Int_knob(f, &m_temporalRadius, "temporal_radius", "Frames each side");
	SetFlags(f, Knob::EARLY_STORE); // also read by split_input()
	SetRange(f, kMinTemporalRadius, kMaxTemporalRadius);
	Tooltip(f, "How many frames before and after the current one to blend in.\n"
			   "1 uses 3 frames, 2 uses 5, 3 uses 7. Each step costs another full fetch of "
			   "the input, and the motion vectors are extrapolated linearly beyond one "
			   "frame, so higher values ghost more on fast motion.");

	Float_knob(f, &m_temporalStrength, "temporal_strength", "Temporal strength");
	Tooltip(f, "Blend between the original frame (0) and the fully accumulated result (1).\n"
			   "Dial back on shots with fast or unreliable motion.");
	SetRange(f, 0.f, 1.f);

	Float_knob(f, &m_mvScale, "mv_scale", "Vector scale");
	Tooltip(f, "Multiplier applied to the motion vectors before warping.\n"
			   "Renderers disagree about units — some write pixels, some write normalised "
			   "screen space. If the warp over- or under-shoots, correct it here.");
	SetRange(f, 0.f, 2.f);

#ifdef DENOISER_HAS_OPTIX
	Bool_knob(f, &m_bOptixNativeTemporal, "optix_native_temporal", "OptiX temporal model");
	Tooltip(f, "OptiX device only. Off (default): the same temporal stage as OIDN, frames "
			   "t-N..t+N accumulated, then OptiX denoises spatially. On: OptiX's own temporal "
			   "model, chained over the N previous frames (no future frames, strength ignored). "
			   "The accumulation measured better on the test suite.");
	SetFlags(f, Knob::STARTLINE);
#endif

	Bool_knob(f, &m_bFlipV, "mv_flip_v", "Flip vector V");
	Tooltip(f, "Negate the vertical component of the motion vectors. Needed for renderers "
			   "whose Y axis points the other way.");
	SetFlags(f, Knob::STARTLINE);
}

int DenoiserIop::knob_changed(Knob *k)
{
	if (k->is("compute_device"))
	{
		// Force device re-initialization on next render.
		{
			device::Lock lock;
			device::release();
		}
		updateDeviceKnobs();
		return 1;
	}
	if (k->is("denoiser"))
	{
		updateDeviceKnobs();
		return 1;
	}
	if (!m_autoDetecting &&
		(k->is("albedo_layer") || k->is("normal_layer") || k->is("motion_layer")))
	{
		const std::string flagName = std::string(k->name()) + "_user_set";
		knob(flagName.c_str())->set_value(1);
		return 1;
	}
	if (k == &Knob::inputChange || k == &Knob::showPanel)
	{
		updateDeviceKnobs();
		autoDetectAOVs();
		return 1;
	}
	return 0;
}

// Auto-fills the layer pickers from common renderer AOV names found on input 0.
// Only fires when the corresponding input isn't directly connected and the picker
// is still at its untouched default, so a deliberate choice is never clobbered —
// though that also means a deliberate "none" is indistinguishable from untouched.
void DenoiserIop::autoDetectAOVs()
{
	if (!input(0))
		return;
	ChannelSet available = input(0)->channels();

	std::set<std::string> exclude;
	foreach (z, m_beautyChannels)
	{
		const char *name = getLayerName(z);
		if (name)
			exclude.insert(name);
	}

	const bool hasAlbedoInput = (node_inputs() > 1 && input(1) != nullptr);
	const bool hasNormalInput = (node_inputs() > 2 && input(2) != nullptr);

	m_autoDetecting = true;
	ChannelSet match;
	if (!hasAlbedoInput && !m_albedoUserSet && m_albedoChannels.size() == 0 &&
		findLayer(available, exclude, AovKind::Albedo, match))
	{
		knob("albedo_layer")->set_text(getLayerName(match.first()));
	}
	if (!hasNormalInput && !m_normalUserSet && m_normalChannels.size() == 0 &&
		findLayer(available, exclude, AovKind::Normal, match))
	{
		knob("normal_layer")->set_text(getLayerName(match.first()));
	}
	if (!m_motionUserSet && m_motionChannels.size() == 0 &&
		findLayer(available, exclude, AovKind::Motion, match))
	{
		knob("motion_layer")->set_text(getLayerName(match.first()));
	}
	m_autoDetecting = false;
}

const char *DenoiserIop::input_label(int n, char *) const
{
	switch (n)
	{
	case 0:
		return "beauty";
	case 1:
		return "albedo";
	case 2:
		return "normal";
	default:
		return 0;
	}
}

void DenoiserIop::_validate(bool for_real)
{
	copy_info();
	// No channel restriction — pass through all input channels. Beauty channels
	// will be overwritten with denoised output.

	const bool hasAlbedoInput = (node_inputs() > 1 && input(1) != nullptr);
	const bool hasNormalInput = (node_inputs() > 2 && input(2) != nullptr);
	knob("albedo_layer")->enable(!hasAlbedoInput);
	knob("normal_layer")->enable(!hasNormalInput);

	m_numRuns = std::clamp(m_numRuns, kMinRuns, kMaxRuns);
	m_temporalRadius = std::clamp(m_temporalRadius, kMinTemporalRadius, kMaxTemporalRadius);
	m_temporalStrength = std::clamp(m_temporalStrength, 0.f, 1.f);
	m_quality = std::clamp(m_quality, 0, kNumQualities - 1);
	m_denoiser = std::clamp(m_denoiser, kDenoiserOidn, kDenoiserOptix);
	m_computeDevice = std::clamp(m_computeDevice, kComputeCpu, 1);
	updateDeviceKnobs();

	// The temporal knobs only mean anything once there is a motion layer to warp with.
	const bool temporalUsable = temporalActive();
	knob("temporal_radius")->enable(temporalUsable);
	knob("mv_scale")->enable(temporalUsable);
	knob("mv_flip_v")->enable(temporalUsable);
}

void DenoiserIop::getRequests(const Box &box, const ChannelSet &channels, int count,
							  RequestOutput &reqData) const
{
	const bool hasAlbedoInput = (node_inputs() > 1 && input(1) != nullptr);
	const bool hasNormalInput = (node_inputs() > 2 && input(2) != nullptr);

	ChannelSet req = channels;
	req += m_beautyChannels;
	if (!hasAlbedoInput && m_albedoChannels.size() > 0)
		req += m_albedoChannels;
	if (!hasNormalInput && m_normalChannels.size() > 0)
		req += m_normalChannels;
	if (temporalActive())
		req += m_motionChannels;

	Iop *iop0 = dynamic_cast<Iop *>(input(0));
	if (iop0)
		iop0->request(box, req, count);

	// Each temporal split is the same upstream node at a different frame and needs
	// its own request, otherwise the offset frames fetch nothing.
	for (int offset = 1; offset < availableSplits(); offset++)
	{
		if (!neighbourInSequence(offsetToDelta(offset, temporalRadius())))
			continue;
		Iop *split = dynamic_cast<Iop *>(neighbourInput(offset));
		// OptiX's temporal model needs each past frame's guides and motion as well.
		if (split && split != iop0)
			split->request(box, optixSelected() ? req : m_beautyChannels, count);
	}

	if (hasAlbedoInput)
	{
		Iop *iop1 = dynamic_cast<Iop *>(input(1));
		if (iop1)
			iop1->request(box, Mask_RGB, count);
	}
	if (hasNormalInput)
	{
		Iop *iop2 = dynamic_cast<Iop *>(input(2));
		if (iop2)
			iop2->request(box, Mask_RGB, count);
	}
}

// ---------------------------------------------------------------------------
// Temporal stage
// ---------------------------------------------------------------------------

void DenoiserIop::applyTemporal(float *colorBuf, const Box &format,
								unsigned int width, unsigned int height)
{
	if (!temporalActive())
		return;

	const int radius = temporalRadius();
	const int mvChans = std::min((int)m_motionChannels.size(), kMaxMotionChannels);
	const size_t numPixels = (size_t)width * height;


	std::vector<float> mv((size_t)numPixels * mvChans, 0.f);
	if (!fetchInterleaved(input(0), m_motionChannels, format, mv.data(), mvChans, width, height))
		return;

	TemporalParams params;
	params.strength = m_temporalStrength;
	params.mvScale = m_mvScale;
	params.flipV = m_bFlipV;

	TemporalAccumulator acc(colorBuf, width, height, mv.data(), mvChans, params);
	if (!acc.usable())
		return;

	// One neighbour buffer at a time keeps peak memory at 2 frames, not 2N+1.
	std::vector<float> neighbour(numPixels * 3, 0.f);
	for (int offset = 1; offset < availableSplits(); offset++)
	{
		if (aborted() || cancelled())
			return;

		const int delta = offsetToDelta(offset, radius);
		if (delta == 0)
			continue;

		// A frame outside the sequence contributes nothing: the per-pixel weight
		// stays lower there and the result degrades smoothly to spatial-only, so
		// the head and tail of a shot do not go black. A Read set to "hold" still
		// returns pixels there (the end frame again), so check the range first:
		// warped by the frame delta, a held frame is misplaced content.
		if (!neighbourInSequence(delta))
			continue;
		if (!fetchInterleaved(neighbourInput(offset), m_beautyChannels, format,
							  neighbour.data(), 3, width, height))
			continue;

		acc.addFrame(delta, neighbour.data());
	}

	acc.finish(colorBuf);
}

// ---------------------------------------------------------------------------
// Shared render helpers
// ---------------------------------------------------------------------------

bool DenoiserIop::optixSelected() const
{
	return m_denoiser == kDenoiserOptix;
}

oidn::Quality DenoiserIop::oidnQuality() const
{
	return _qualityValues[std::clamp(m_quality, 0, kNumQualities - 1)];
}

int DenoiserIop::oidnDeviceType() const
{
	// OptiX falling back to OIDN keeps to the GPU it asked for.
	if (optixSelected() || m_computeDevice != kComputeCpu)
		return kGpuDeviceType;
	return 0;
}

void DenoiserIop::updateDeviceKnobs()
{
	const bool optix = optixSelected();
	const bool oidnCpu = !optix && m_computeDevice == kComputeCpu;
	knob("compute_device")->enable(!optix);
	knob("affinity")->enable(oidnCpu);
	// OptiX reads the limit as its GPU memory budget, and tiles past it.
	knob("maxmem")->enable(oidnCpu || optix);
	knob("quality")->enable(!optix);
	knob("prefilter_aux")->enable(!optix);
	knob("temporal_strength")->enable(temporalActive() && !(optix && m_bOptixNativeTemporal));
#ifdef DENOISER_HAS_OPTIX
	knob("optix_native_temporal")->enable(temporalActive() && optix);
#endif
}

Channel DenoiserIop::beautyAlphaChannel() const
{
	int channelCount = 0;
	foreach (z, m_beautyChannels)
	{
		if (channelCount == 3)
			return z;
		channelCount++;
	}
	return Chan_Black;
}

// Passthrough: the plane's channels the denoiser does not write, copied from
// input 0. Skipping the written ones saves a full fetch of the RGBA pixels.
void DenoiserIop::copyInputToPlane(ImagePlane &plane, const ChannelSet &written)
{
	Iop *firstInput = dynamic_cast<Iop *>(input(0));
	if (!firstInput)
		return;
	ChannelSet passthrough = plane.channels();
	passthrough -= written;
	if (passthrough.empty())
		return;
	ImagePlane passPlane(plane.bounds(), false, passthrough, passthrough.size());
	fetchPlaneInBands(firstInput, passPlane);
	const size_t copyFloats = (size_t)std::min(plane.chanStride(), passPlane.chanStride());
	int passIndex = 0;
	foreach (z, passthrough)
	{
		const int planeIndex = planeChannelIndex(plane, z);
		std::memcpy(&plane.writable()[plane.chanStride() * planeIndex],
					&passPlane.readable()[passPlane.chanStride() * passIndex],
					copyFloats * sizeof(float));
		passIndex++;
	}
}

// ---------------------------------------------------------------------------
// Render
// ---------------------------------------------------------------------------

void DenoiserIop::renderStripe(ImagePlane &plane)
{
	if (aborted() || cancelled())
		return;
	// Falls through to OIDN only when OptiX cannot start at all.
	if (optixSelected() && renderOptix(plane))
		return;
	renderOidn(plane);
}

static Iop *build(Node *node) { return new DenoiserIop(node); }
const Iop::Description DenoiserIop::d("Denoiser", "Filter/Denoiser", build);
