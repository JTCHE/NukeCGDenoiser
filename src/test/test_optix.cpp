// Standalone check of core/optix_denoiser: no Nuke. Needs an NVIDIA GPU.
// Denoises a noisy flat grey image spatially, tiled and temporally, and checks the
// result is finite and closer to grey than the input.
#include "../core/optix_denoiser.h"

#include <cmath>
#include <cstdio>
#include <random>
#include <vector>

namespace {

int failures = 0;

void check(const char* name, bool passed)
{
	std::printf("%s  %s\n", passed ? "PASS" : "FAIL", name);
	if (!passed)
		failures++;
}

double errorFromGrey(const std::vector<float>& image)
{
	double sum = 0.0;
	for (size_t i = 0; i < image.size(); i += 4)
		for (int channel = 0; channel < 3; channel++)
			sum += std::pow(image[i + channel] - 0.5, 2.0);
	return std::sqrt(sum / (image.size() / 4 * 3));
}

} // namespace

int main()
{
	const unsigned width = 640;
	const unsigned height = 360;
	std::mt19937 generator(7);
	std::normal_distribution<float> noise(0.f, 0.2f);
	std::vector<float> noisy((size_t)width * height * 4);
	for (size_t i = 0; i < noisy.size(); i++)
		noisy[i] = (i % 4 == 3) ? 1.f : std::max(0.f, 0.5f + noise(generator));
	std::vector<float> albedo((size_t)width * height * 3, 0.5f);
	std::vector<float> normal((size_t)width * height * 3, 0.f);
	for (size_t i = 2; i < normal.size(); i += 3)
		normal[i] = 1.f;
	std::vector<float> flow((size_t)width * height * 2, 0.f);
	const double inputError = errorFromGrey(noisy);

	denoiser::optix::Frame frame;
	frame.color = noisy.data();
	std::vector<float> output((size_t)width * height * 4);

	denoiser::optix::Settings settings;
	denoiser::optix::Report report = denoiser::optix::denoise({frame}, width, height, settings, output.data());
	std::printf("spatial: error '%s', tile %u, rms %.4f -> %.4f\n", report.error.c_str(), report.tileSize,
				inputError, errorFromGrey(output));
	check("spatial runs", report.error.empty());
	check("spatial denoises", errorFromGrey(output) < inputError * 0.5);

	frame.albedo = albedo.data();
	frame.normal = normal.data();
	settings.denoiseAlpha = true;
	settings.memoryLimitBytes = 64u << 20;
	report = denoiser::optix::denoise({frame}, width, height, settings, output.data());
	std::printf("tiled+aux: error '%s', tile %u, rms %.4f\n", report.error.c_str(), report.tileSize,
				errorFromGrey(output));
	check("tiled runs", report.error.empty() && report.tileSize > 0);
	check("tiled denoises", errorFromGrey(output) < inputError * 0.5);

	settings.memoryLimitBytes = 0;
	denoiser::optix::Frame current = frame;
	current.flow = flow.data();
	report = denoiser::optix::denoise({frame, current}, width, height, settings, output.data());
	std::printf("temporal: error '%s', rms %.4f\n", report.error.c_str(), errorFromGrey(output));
	check("temporal runs", report.error.empty());
	check("temporal denoises", errorFromGrey(output) < inputError * 0.5);

	std::printf("\n%s (%d failures)\n", failures ? "FAILED" : "OK", failures);
	return failures ? 1 : 0;
}
