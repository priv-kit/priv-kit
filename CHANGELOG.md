# What's Changed

<!--
Keep only the changes for the current release in this file.
Replace the content when preparing the next release; release history is preserved by GitHub Releases.
-->

- Preserve existing groups and retain Linux capabilities where supported when switching UserService UIDs, including across execution of `app_process`.
- Merge supplementary groups from `system_server` for system services and adbd for shell services. When adbd cannot be read, use an Android-version-specific AOSP group list without changing debugging settings.
- Simplify the native launcher and update the UserService documentation.
