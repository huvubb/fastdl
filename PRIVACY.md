# Privacy Policy for FastDL

**Effective Date:** December 19, 2026

FastDL is an open-source multi-threaded HTTP/HTTPS/FTP and eD2k download client. This policy describes what information FastDL accesses, stores locally, and transmits, as well as how you can control and delete it.

## 1. Telemetry and Personal Data Collection

- FastDL has **no telemetry, no analytics, no accounts, and no automatic crash reporting**.
- FastDL does **not** send any data to the developer or any analytics provider.

## 2. Information Accessed and Persisted Locally

- **Download URLs and resume metadata (`.dlmeta` / `.part`):** When downloading via HTTP/HTTPS/FTP, FastDL stores resume state inside a local `.fastdl/` folder alongside your chosen download directory. This metadata may include the full download URL, ETag/content length, and chunk progress.
- **User-supplied cookies and custom headers:** Options such as `--cookie`, `--header`, `--referer`, and `--ua` are used only in memory to send requests to the download server URL that you explicitly provide.
- **eD2k `userhash`:** For eD2k protocol participation, FastDL generates and stores a persistent eD2k `userhash` locally in its configuration file.
- **eD2k partial files:** Stored locally in `.ed2kpart/` inside your download directory for resume support.

## 3. Network Transmission and Recipients

- **HTTP/HTTPS/FTP downloads:** Your URL and any optional `--cookie`, `--header`, `--referer`, or `--ua` values are sent **solely to the remote server specified in your download URL** (or via the `--proxy` you explicitly configure).
- **eD2k downloads:** When you explicitly invoke eD2k commands, your `userhash` and protocol handshake metadata are transmitted to the eD2k servers and peers participating in the swarm (as required by the eD2k protocol).

## 4. Retention and Deletion

- All local metadata and configuration remain solely on your device.
- Remove `.fastdl/` and `.ed2kpart/` from your download directory to delete resume metadata (including any stored URLs in `.dlmeta`).
- Remove the FastDL configuration file/folder (or uninstall and delete the portable directory) to clear the persisted eD2k `userhash`.

## 5. Contact

If you have questions about this privacy policy, please open an issue at https://github.com/huvubb/fastdl/issues.
