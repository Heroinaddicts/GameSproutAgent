"""Fixtures for the official REA MCP metadata projections, all without code."""


def cases():
    from ReaManagedChecks import api_sample
    from ReaPackageChecks import go_samples, package_sample

    managed = api_sample()
    nuget = package_sample({
        "Demo.nuspec": b"""<package><metadata>
            <id>Demo.Library</id><version>1.0.0</version>
            <authors>OmittedAuthor</authors><description>OmittedDescription</description>
            <dependencies><dependency id="Demo.Text" version="1.0" /></dependencies>
            </metadata></package>""",
        "notes/OmittedName.txt": b"OmittedPayload",
    })
    vsix = package_sample({
        "extension.vsixmanifest": b"""<PackageManifest><Metadata>
            <Identity Id="Demo.Extension" Version="1.0.0" TargetPlatform="win32-x64"/>
            <Description>OmittedDescription</Description>
            </Metadata></PackageManifest>""",
        "extension/package.json": b"""{"name":"Extension","publisher":"Demo","version":"1.0.0",
            "activationEvents":["*"],"contributes":{"commands":[{"command":"OmittedCommand","title":"OmittedTitle"}]}}""",
    })
    _, go = next(go_samples())
    return {
        "inspect_managed_artifact": (managed, None, "Numbers"),
        "inspect_managed_members": (managed, None, "Numbers"),
        "inventory_managed_features": (managed, None, "enum_count"),
        "compare_managed_members": (managed, api_sample(updated=True), "unchanged"),
        "inspect_nuget_nupkg": (nuget, None, "Demo.Library"),
        "inspect_vsix_package": (vsix, None, "Demo.Extension"),
        "inspect_go_binary": (go, None, "go1.24.2"),
    }
