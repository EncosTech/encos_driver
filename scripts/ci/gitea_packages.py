# SPDX-FileCopyrightText: 2026 Encos
# SPDX-License-Identifier: MIT
"""Gitea 包发布使用的 HTTP 状态处理。"""

import json
import os
import urllib.error
import urllib.request

GITEA_URL = "https://git.in.encos.cn"
PACKAGE_OWNER = "packages"
PACKAGE_API = f"/api/packages/{PACKAGE_OWNER}"


def package_credential():
    credential = os.environ.get("USER_PASSWORD")
    if not credential:
        raise ValueError("USER_PASSWORD is required")
    return credential


class NoRedirect(urllib.request.HTTPRedirectHandler):
    def redirect_request(self, req, fp, code, msg, headers, newurl):
        return None


class GiteaPackages:
    def __init__(self, authorization):
        self.authorization = authorization
        self.opener = urllib.request.build_opener(NoRedirect)

    def _request(self, method, path, expected, data=None, headers=None, parse_json=False):
        request = urllib.request.Request(GITEA_URL + path, data=data, method=method,
                                         headers={"Authorization": self.authorization, **(headers or {})})
        result = None
        try:
            with self.opener.open(request, timeout=300) as response:
                status = response.status
                if parse_json and status == 200:
                    result = json.load(response)
                    if not isinstance(result, dict):
                        raise ValueError(f"Invalid Gitea JSON object for {path}")
        except urllib.error.HTTPError as error:
            with error:
                status = error.code
        except (urllib.error.URLError, TimeoutError):
            raise ValueError(f"Gitea {method} transport failed for {path}") from None
        if status not in expected:
            raise ValueError(f"Gitea {method} {path} failed: HTTP {status}")
        return result if parse_json else status

    def exists(self, path, binary=False):
        if binary:
            # 只读取响应状态。对象存储重定向也表示包文件存在。
            return self._request("GET", path, (200, 206, 302, 303, 307, 308, 404),
                                 headers={"Range": "bytes=0-0"}) != 404
        return self._request("GET", path, (200, 404)) == 200

    def get_json(self, path):
        return self._request("GET", path, (200, 404), headers={"Accept": "application/json"}, parse_json=True)

    def delete(self, path):
        if self._request("DELETE", path, (200, 204, 404)) != 404:
            print(f"Deleted previous package: {path}")

    def upload(self, path, archive):
        self._request("PUT", path, (200, 201, 204), data=archive.read_bytes(),
                      headers={"Content-Type": "application/octet-stream"})
        print(f"Published: {archive.name} -> {path}")
