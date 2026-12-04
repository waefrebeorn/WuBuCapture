#version 450
/* One filtered tap per output pixel from the decoded 1920x1080 RGBA image.
   Filtering is linear here because the source has already been de-subsampled:
   sampling the *packed* YUY2 image would blend Y0 with U, which is exactly the
   mistake the D3D11 path made by using tex.Load() and calling it scaling. */
layout(binding = 0) uniform sampler2D uImg;
layout(location = 0) in vec2 vUv;
layout(location = 0) out vec4 oCol;

void main() {
    oCol = vec4(texture(uImg, vUv).rgb, 1.0);
}
