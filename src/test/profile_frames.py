"""Times a Read -> Denoiser -> Write render per frame, for the per-stage profile.

Usage: Nuke17.0.exe -i -t profile_frames.py <input ####.exr> <beauty layer> <output folder> <CPU|CUDA|OptiX|none>
Env:   PROFILE_FRAMES  frames to render in order, space separated (Nuke eats numeric arguments).
       PROFILE_AUX     1 = albedo + N layers as guides (default 1).
       DENOISER_PROFILE=1 makes the node print one "[profile]" line of stage times per frame.
Device "none" renders Read -> Write only: the cost Nuke pays without the node.
The first frame pays the one-time setup; later frames are the warm per-frame cost.
"""
import os
import sys
import time

import nuke

input_pattern, layer, output_folder, device = sys.argv[1:5]
frames = [int(frame) for frame in os.environ["PROFILE_FRAMES"].split()]
use_aux = os.environ.get("PROFILE_AUX", "1") == "1"

read = nuke.nodes.Read(file=input_pattern, first=min(frames), last=max(frames))
read.channels()
source = read
if device != "none":
    source = nuke.nodes.Denoiser(inputs=[read])
    # The old "device" word (CPU, CUDA, OptiX) maps to the Denoiser and Device knobs.
    source.knob("device").fromScript(device)
    source["beauty_layer"].setValue(layer)
    source["albedo_layer"].setValue("albedo" if use_aux else "none")
    source["normal_layer"].setValue("N" if use_aux else "none")
else:
    source = nuke.nodes.Shuffle2(inputs=[read], **{"in1": layer})

name = "profile_%s.####.exr" % device.lower()
write = nuke.nodes.Write(inputs=[source], file=os.path.join(output_folder, name).replace("\\", "/"),
                         file_type="exr", channels="rgba")
for frame in frames:
    start = time.perf_counter()
    nuke.execute(write, frame, frame)
    sys.stderr.write("[frame] %d %s %.1f ms\n" % (frame, device, (time.perf_counter() - start) * 1000))
