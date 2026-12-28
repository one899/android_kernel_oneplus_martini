/* SPDX-License-Identifier: GPL-2.0-only */

static struct msm_dsi *martini_dsi_from_encoder(struct drm_encoder *encoder)
{
	struct drm_bridge *bridge;
	struct msm_dsi *dsi;

	if (!of_machine_is_compatible("oneplus,martini"))
		return NULL;

	bridge = drm_bridge_chain_get_first_bridge(encoder);
	if (!bridge || bridge->funcs != &dsi_mgr_bridge_funcs)
		return NULL;
	dsi = dsi_mgr_get_dsi(dsi_mgr_bridge_get_id(bridge));
	return dsi && dsi->next_bridge ? dsi : NULL;
}

void msm_dsi_martini_set_refresh_for_crtc(struct drm_crtc *crtc, bool enabled)
{
	struct drm_encoder *encoder;

	drm_for_each_encoder_mask(encoder, crtc->dev, crtc->state->encoder_mask) {
		struct msm_dsi *dsi = martini_dsi_from_encoder(encoder);
		int ret;

		if (!dsi)
			continue;
		ret = msm_dsi_host_martini_set_refresh(dsi->host, enabled);
		if (ret)
			DRM_ERROR("panel refresh command failed: %d\n", ret);
	}
}

bool msm_dsi_martini_frame_pending(struct drm_encoder *encoder)
{
	struct msm_dsi *dsi = martini_dsi_from_encoder(encoder);

	return dsi && msm_dsi_host_martini_frame_pending(dsi->host);
}

void msm_dsi_martini_frame_done(struct drm_encoder *encoder)
{
	struct msm_dsi *dsi = martini_dsi_from_encoder(encoder);

	if (dsi)
		msm_dsi_host_martini_frame_done(dsi->host);
}
