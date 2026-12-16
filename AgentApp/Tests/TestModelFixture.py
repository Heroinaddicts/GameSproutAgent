"""Small model-services v2 fixtures for isolated desktop profiles."""
import json


def write_model(profile, base_url, model, *, context_window=0, profile_id="fixture"):
    profile.mkdir(parents=True, exist_ok=True)
    service = dict(id=profile_id, name="Fixture", model=model, baseUrl=base_url,
                   contextWindow=context_window)
    (profile / "model-services.json").write_bytes(json.dumps(
        dict(version=2, defaultId=profile_id, profiles=[service])).encode())


def offline_profile(profile):
    # Leave the actual saved file in place across recovery/restart.
    if not (profile / "model-services.json").exists():
        write_model(profile, "http://127.0.0.1:1/v1", "offline-fixture")
    return str(profile)
