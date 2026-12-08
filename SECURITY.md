# Security Policy

## Supported Versions

Security fixes are included in releases later than the affected version.
For example, a vulnerability found in `0.21.3` may be fixed in `0.21.4`, `0.22.0`, or a later release.
We do not guarantee security fixes for previous releases.
Users are encouraged to upgrade to a release that includes the relevant security fix.

## Scope

This policy covers the OvenMediaEngine source code and the official releases of this repository.
Vulnerabilities in third-party libraries that OvenMediaEngine uses, such as OpenSSL or FFmpeg, should be reported to the respective projects.
Please also report them here if the way OvenMediaEngine uses a library, or the library version it ships with, makes the vulnerability exploitable.
Issues that arise solely from intentionally insecure configurations, such as disabling authentication or exposing management APIs without proper access controls, are generally out of scope.
However, vulnerabilities caused by insecure default settings or security behavior that contradicts the documentation are within scope.

## Reporting a Vulnerability

Please do not report security vulnerabilities through public GitHub issues, pull requests, or discussions.
Ordinary bugs and feature requests that do not affect security belong in the public issue tracker.
Use one of the following private channels.

### GitHub Private Vulnerability Reporting

Submit a private report through the [vulnerability reporting form](https://github.com/OvenMediaLabs/OvenMediaEngine/security/advisories/new) of this repository.

### Email

Send the report to <security@ovenmedia.com>.

This address is for vulnerability reports only.

### What to Include

- A description of the vulnerability and its impact
- The affected version or commit, and the configuration used
- Steps to reproduce on a released version or the current `master` branch, and a proof of concept if available
- The observed result, such as a crash log or a stack trace
- A suggested fix, if you have one
- Whether you used AI tools, and how
- How you would like to be credited, such as a name or a GitHub username

### Testing Guidelines

Please test only against an instance that you run yourself.
Do not attack systems you do not own, and do not access or modify data that belongs to others.

## AI-Assisted Reports

You must state whether you used AI tools in any way, such as to find the vulnerability, to write the report, or to test it, and how you used them.
A report without this statement may be closed.
AI tools often produce inaccurate or fabricated findings, so please verify the finding yourself before reporting it.
Reports that include a working reproduction are reviewed with priority.
Reports without one may take longer to review, and we may ask for more information or close them if we cannot reproduce the problem.

## What to Expect

We aim to acknowledge receipt of every report within 5 business days.
If you have not received an acknowledgement within 6 business days, please contact us again.
We may not always be able to respond in time, but we will do our best.

1. We review the report and confirm whether it is a valid vulnerability.
2. We develop and verify a fix privately.
3. We release the fix in a new version.
4. We publish a security advisory when the fixed version is released, and request a CVE when the issue warrants one.

## Coordinated Disclosure

Please keep the vulnerability and any proof of concept confidential until the fixed version is released and the advisory is published.
We coordinate the disclosure timing with the reporter.
We aim to release a fix within 90 days of the report.
If additional time is required, we will discuss an extension and agree on a revised disclosure timeline with you.
If you need a specific disclosure timeline, please say so in your report.

## Credit

Reporters are credited in the security advisory unless they prefer to stay anonymous.
If multiple people independently report the same vulnerability, credit will generally be given to the reporter of the first valid report received.
