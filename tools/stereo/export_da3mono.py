"""Export Depth Anything 3 Mono Large (Apache-2.0) to ONNX for Veyra 3D.

Same interface as the Depth Anything V2 model it replaces:
  input  pixel_values    [batch_size, 3, height, width]  float32, ImageNet-normalised RGB
  output predicted_depth [batch_size, height, width]     float32, inverse depth (larger = nearer)
DA3 Mono predicts depth = exp(logit); we output exp(-logit) = 1/depth, which is what the
stereo warp needs and stays in range in fp16. Sky post-processing (quantiles) is left out:
the stereo stage's own range statistics handle far regions.
usage: python export_da3mono.py <out_dir> <width> <height>   (fixed size, multiples of 14)
"""
import sys, pathlib, torch


from huggingface_hub import hf_hub_download
from safetensors.torch import load_file
from depth_anything_3.cfg import create_object, load_config
from depth_anything_3.registry import MODEL_REGISTRY

out = pathlib.Path(sys.argv[1]); out.mkdir(parents=True, exist_ok=True)
W, H = int(sys.argv[2]), int(sys.argv[3])
assert W % 14 == 0 and H % 14 == 0
# Build the network from the official config and load the official weights directly
# (the DA3 API module also pulls in video/3D export tools that are not needed here).
net = create_object(load_config(MODEL_REGISTRY["da3mono-large"])).eval()
state = load_file(hf_hub_download("depth-anything/DA3MONO-LARGE", "model.safetensors"))
state = {k.removeprefix("model."): v for k, v in state.items()}
missing, unexpected = net.load_state_dict(state, strict=False)
print("weights: missing", len(missing), "unexpected", len(unexpected), missing[:5], unexpected[:5])
assert not missing, "weights did not match the network"
net.head.activation = "linear"  # we apply exp(-x) ourselves


class Mono(torch.nn.Module):
    def __init__(self, net):
        super().__init__()
        self.backbone, self.head = net.backbone, net.head

    def forward(self, pixel_values):
        dtype = next(self.head.parameters()).dtype
        x = pixel_values.to(dtype).unsqueeze(1)  # (B, N=1, 3, H, W); fp32 in, model precision inside
        h, w = x.shape[-2], x.shape[-1]
        feats, _ = self.backbone(x, cam_token=None, export_feat_layers=[])
        logit = self.head(feats, h, w, patch_start_idx=0)["depth"].float()  # (B, 1, H, W)
        return torch.exp(-logit.reshape(logit.shape[0], h, w))  # fp32 out


def export(model, path):
    torch.onnx.export(model, (torch.randn(1, 3, H, W),), str(path), input_names=["pixel_values"],
                      output_names=["predicted_depth"],
                      opset_version=17, dynamo=False)
    print("saved", path, path.stat().st_size // (1 << 20), "MiB")


model = Mono(net).eval()
with torch.no_grad():
    ref = model(torch.randn(1, 3, H, W))
print("torch ok", tuple(ref.shape), float(ref.min()), float(ref.max()))
export(model.half(), out / f"depth_anything_v3_mono_large_fp16_{W}x{H}.onnx")
