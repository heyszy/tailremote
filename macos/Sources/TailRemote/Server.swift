import CoreGraphics
import Darwin
import Foundation
import ImageIO

struct HostRequest: Sendable {
    let method: String
    let path: String
    let body: Data
    let local: Bool
    let direct: Bool
    let directToken: String?
    let clientIP: String?
    let hostHeader: String?
    let query: [String: String]

    init(
        method: String,
        path: String,
        body: Data,
        local: Bool,
        direct: Bool,
        directToken: String?,
        clientIP: String?,
        hostHeader: String?,
        query: [String: String] = [:]
    ) {
        self.method = method
        self.path = path
        self.body = body
        self.local = local
        self.direct = direct
        self.directToken = directToken
        self.clientIP = clientIP
        self.hostHeader = hostHeader
        self.query = query
    }
}

struct HostResponse: Sendable {
    let status: Int
    let headers: [String: String]
    var body = Data()
    var file: HTTPFileBody?

    init(status: Int, headers: [String: String], body: Data = Data(), file: HTTPFileBody? = nil) {
        self.status = status
        self.headers = headers
        self.body = body
        self.file = file
    }

    @inline(never)
    init(status: Int, type: String, body: Data, extraHeaders: [String: String] = [:]) {
        var headers: [String: String] = [
            "content-type": type,
            "cache-control": "no-store",
            "x-frame-options": "DENY",
            "x-content-type-options": "nosniff"
        ]
        for (key, value) in extraHeaders {
            headers[key.lowercased()] = value
        }
        self.status = status
        self.headers = headers
        self.body = body
    }

    @inline(never)
    static func json(_ value: Any, status: Int = 200, extraHeaders: [String: String] = [:]) throws -> Self {
        Self(status: status, type: "application/json", body: try JSONSerialization.data(withJSONObject: value), extraHeaders: extraHeaders)
    }

    @inline(never)
    static func error(_ message: String, status: Int, code: String? = nil, authRequired: Bool = false, extraHeaders: [String: String] = [:]) -> Self {
        var fields: [String: Any] = ["error": message]
        if let code { fields["code"] = code }
        if authRequired { fields["authRequired"] = true }
        return Self(status: status, type: "application/json", body: (try? JSONSerialization.data(withJSONObject: fields)) ?? Data(), extraHeaders: extraHeaders)
    }
}

actor HostHTTPServer {
    typealias Handler = @Sendable (HostRequest) async throws -> HostResponse
    typealias UploadCreator = @Sendable (String, String, String?, String?, Bool, String?) async throws -> (url: URL, handle: FileHandle?, relativePath: String, releaseLease: (@Sendable () -> Void)?)
    typealias DownloadLookup = @Sendable (String) async -> (url: URL, name: String)?
    typealias TailscaleProxyVerifier = @Sendable (_ clientIP: String, _ clientPort: UInt16, _ serverPort: UInt16) -> Bool

    private static let directCookieName = "tr_direct"
    private static let authWindowSeconds: TimeInterval = 60
    private static let authMaxFailures = 5
    private static let authMaxTrackedPeers = 256

    private let listener: TailHTTPServer
    private let pacer: HTTPTransferPacer
    private var directListener: TailHTTPServer?
    private var directTask: Task<Void, Never>?
    private var directConfig = DirectNetworkConfig()
    private var directGeneration: UInt64 = 0
    private var authFailures: [String: [Date]] = [:]

    private let webRoot: URL
    private let handler: Handler
    private let createUpload: UploadCreator
    private let downloadLookup: DownloadLookup
    private let appleTouchIconProvider: (@Sendable () -> Data?)?
    private let tailscaleProxyVerifier: TailscaleProxyVerifier
    nonisolated let localKey: String
    private let localKeyURL: URL?
    private var persistedLocalKey = false
    private var remoteOrigin: String?
    private var remoteAvailable = false

    /// Thread-safe lazily-cached 180×180 PNG rendered once from `TailRemote.icns` in the app bundle.
    static let cachedAppleTouchIconPNG: Data? = {
        guard let url = Bundle.main.url(forResource: "TailRemote", withExtension: "icns") else {
            return nil
        }
        return renderAppleTouchIconPNG(from: url)
    }()

    static func renderAppleTouchIconPNG(from icnsURL: URL, size: Int = 180) -> Data? {
        guard let source = CGImageSourceCreateWithURL(icnsURL as CFURL, nil),
              let cgImage = CGImageSourceCreateImageAtIndex(source, 0, nil) else {
            return nil
        }
        let colorSpace = CGColorSpace(name: CGColorSpace.sRGB) ?? CGColorSpaceCreateDeviceRGB()
        guard let ctx = CGContext(
            data: nil,
            width: size,
            height: size,
            bitsPerComponent: 8,
            bytesPerRow: 0,
            space: colorSpace,
            bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue
        ) else {
            return nil
        }
        ctx.interpolationQuality = .high
        ctx.draw(cgImage, in: CGRect(x: 0, y: 0, width: size, height: size))
        guard let scaled = ctx.makeImage(),
              let data = CFDataCreateMutable(nil, 0),
              let dest = CGImageDestinationCreateWithData(data, "public.png" as CFString, 1, nil) else {
            return nil
        }
        CGImageDestinationAddImage(dest, scaled, nil)
        guard CGImageDestinationFinalize(dest) else { return nil }
        return data as Data
    }

    init(
        webRoot: URL,
        port: UInt16 = TSAccess.localPort,
        handler: @escaping Handler,
        createUpload: @escaping UploadCreator,
        downloadLookup: @escaping DownloadLookup,
        appleTouchIconProvider: (@Sendable () -> Data?)? = nil,
        pacer: HTTPTransferPacer = .shared,
        tailscaleProxyVerifier: @escaping TailscaleProxyVerifier = {
            TailscaleProxyPeer.isTrustedLoopbackProxy(clientIP: $0, clientPort: $1, serverPort: $2)
        },
        localKey: String = LocalKeyStore.generateKey(),
        localKeyURL: URL? = nil
    ) {
        self.pacer = pacer
        self.listener = TailHTTPServer(host: "127.0.0.1", port: port, pacer: pacer)
        self.webRoot = webRoot
        self.handler = handler
        self.createUpload = createUpload
        self.downloadLookup = downloadLookup
        self.appleTouchIconProvider = appleTouchIconProvider
        self.tailscaleProxyVerifier = tailscaleProxyVerifier
        self.localKey = localKey
        self.localKeyURL = localKeyURL
    }

    func setRemoteURL(_ url: URL?) {
        remoteOrigin = url?.absoluteString
        remoteAvailable = url != nil
    }

    func markRemoteUnavailable() {
        remoteAvailable = false
    }
    func waitUntilListening() async throws { try await listener.waitUntilListening() }

    var listeningPort: UInt16? {
        get async {
            await listener.listeningPort
        }
    }

    func stop() async {
        directGeneration &+= 1
        directConfig.enabled = false
        await stopDirect()
        await listener.stop()
        if persistedLocalKey, let localKeyURL {
            LocalKeyStore.remove(at: localKeyURL, matching: localKey)
            persistedLocalKey = false
        }
    }

    func run() async throws {
        if let localKeyURL {
            try LocalKeyStore.write(localKey, to: localKeyURL)
            persistedLocalKey = true
        }
        defer {
            if persistedLocalKey, let localKeyURL {
                LocalKeyStore.remove(at: localKeyURL, matching: localKey)
                persistedLocalKey = false
            }
        }
        try await listener.run { request in await self.httpResponse(to: request) }
    }

    func configureDirect(_ config: DirectNetworkConfig) async throws {
        directGeneration &+= 1
        let gen = directGeneration

        if !config.enabled {
            directConfig = config
            clearAllAuthFailures()
            await stopDirect()
            return
        }

        let listenerAlive: Bool
        if let directListener {
            listenerAlive = await directListener.listeningPort != nil
        } else {
            listenerAlive = false
        }
        guard gen == directGeneration else { return }

        let needsRestart = !listenerAlive || directConfig.port != config.port
        guard needsRestart else {
            directConfig = config
            clearAllAuthFailures()
            return
        }

        // Start the new listener before stopping the existing one.
        let newServer = TailHTTPServer(host: "0.0.0.0", port: config.port, reuse: true, pacer: pacer)
        let newTask = Task {
            do { try await newServer.run { request in await self.httpResponseDirect(to: request) } }
            catch is CancellationError { }
            catch {
                NSLog("TailRemote Direct HTTP: %@", error.localizedDescription)
            }
        }
        do {
            try await newServer.waitUntilListening()
        } catch {
            await newServer.stop()
            newTask.cancel()
            throw error
        }

        guard gen == directGeneration else {
            await newServer.stop()
            newTask.cancel()
            return
        }

        let oldServer = directListener
        let oldTask = directTask
        directListener = newServer
        directTask = newTask
        directConfig = config
        clearAllAuthFailures()

        if let oldServer {
            await oldServer.stop()
        }
        oldTask?.cancel()
    }

    private func stopDirect() async {
        let server = directListener
        let task = directTask
        directListener = nil
        directTask = nil
        if let server {
            await server.stop()
        }
        task?.cancel()
    }

    // MARK: - Loopback & Tailscale Serve Handler

    private func httpResponse(to request: HTTPRequest) async -> HostResponse {
        let headers = request.headers
        // Serve passes the original authority. Never accept a public Funnel request.
        guard headers["tailscale-funnel-request"] == nil,
              let host = headers["host"] else {
            return .error("Private connection required.", status: 403)
        }
        let boundPort = await listeningPort
        let localAuthority = boundPort.map { "127.0.0.1:\($0)" }
        let localSecretOk = !localKey.isEmpty
            && headers["x-tailremote-local"].map { DirectNetworkConfig.constantTimeEqual($0, localKey) } == true
        let local = host == localAuthority && headers["x-forwarded-for"] == nil && localSecretOk
        let origin = (local ? "http://" : "https://") + host
        let isVerifiedRemote = !local
            && origin == remoteOrigin
            && headers["x-forwarded-for"] != nil
            && boundPort.map { tailscaleProxyVerifier(request.clientIP, request.clientPort, $0) } == true
        guard local || isVerifiedRemote else {
            return .error("Unknown host.", status: 403)
        }
        if !local && !remoteAvailable {
            if request.path.hasPrefix("/api/") && request.method != "GET",
               !originMatches(headers["origin"], expected: origin) {
                return .error("Open this action from TailRemote.", status: 403)
            }
            return .error(
                TSAccess.AccessError.reconnecting.errorDescription ?? "Tailscale is reconnecting...",
                status: 503,
                extraHeaders: ["Retry-After": "5"]
            )
        }

        let clientIP = headers["x-forwarded-for"]?.split(separator: ",").last?
            .trimmingCharacters(in: .whitespaces)
        return await response(to: request, local: local, direct: false, origin: origin, clientIP: clientIP, hostHeader: host)
    }

    // MARK: - Direct Network (LAN / VPN) Handler

    private func httpResponseDirect(to request: HTTPRequest) async -> HostResponse {
        guard directConfig.enabled, !directConfig.token.isEmpty else {
            return .error("Direct Network is disabled.", status: 403)
        }
        let headers = request.headers
        guard headers["tailscale-funnel-request"] == nil,
              let host = headers["host"], !host.isEmpty else {
            return .error("Direct connection required.", status: 403)
        }

        // Direct Network listener is plain HTTP exposed directly on LAN/VPN; never trust
        // client-supplied X-Forwarded-Proto or X-Forwarded-For headers.
        let origin = "http://" + host
        let peerIP = request.clientIP

        // Short QR/link bootstrap: GET /T/<token> or /t/<token> sets HttpOnly cookie and redirects to /.
        if request.method == "GET",
           (request.path.hasPrefix("/T/") || request.path.hasPrefix("/t/")) {
            let pathToken = String(request.path.dropFirst(3))
            if !pathToken.isEmpty && !pathToken.contains("/") {
                if let retryAfter = rateLimitRetryAfter(peerIP) {
                    return rateLimitedResponse(retryAfter: retryAfter)
                }
                let matchedToken = directConfig.token
                if DirectNetworkConfig.tokenMatches(pathToken, expected: matchedToken) {
                    clearAuthFailures(peerIP)
                    return HostResponse(
                        status: 302,
                        headers: [
                            "location": "/",
                            "cache-control": "no-store",
                            "referrer-policy": "no-referrer",
                            "set-cookie": makeDirectCookie(token: matchedToken),
                            "x-frame-options": "DENY",
                            "x-content-type-options": "nosniff"
                        ]
                    )
                }
                recordAuthFailure(peerIP)
                return HostResponse(
                    status: 302,
                    headers: [
                        "location": "/",
                        "cache-control": "no-store",
                        "x-frame-options": "DENY",
                        "x-content-type-options": "nosniff"
                    ]
                )
            }
        }

        // One-click QR / link bootstrap: GET /?token=<secret> sets HttpOnly cookie and strips token from URL.
        if request.method == "GET" && !request.path.hasPrefix("/api/"),
           let queryToken = request.query["token"], !queryToken.isEmpty {
            if let retryAfter = rateLimitRetryAfter(peerIP) {
                return rateLimitedResponse(retryAfter: retryAfter)
            }
            let matchedToken = directConfig.token
            if DirectNetworkConfig.tokenMatches(queryToken, expected: matchedToken) {
                clearAuthFailures(peerIP)
                let base = await response(to: request, local: false, direct: true, origin: origin, clientIP: peerIP, hostHeader: host, inlineStatus: true)
                return makeBootstrapResponse(base: base, path: request.path, token: matchedToken)
            }
            recordAuthFailure(peerIP)
        }

        // Handle POST /api/auth before checking cookie.
        if request.path == "/api/auth" && request.method == "POST" {
            guard originMatches(headers["origin"], expected: origin) else {
                return .error("Open this action from TailRemote.", status: 403)
            }
            return await handleDirectAuth(request, peerIP: peerIP)
        }

        var authenticated = false
        var clearStaleCookie = false
        if let cookieValue = extractDirectCookie(request) {
            if let retryAfter = rateLimitRetryAfter(peerIP) {
                return rateLimitedResponse(retryAfter: retryAfter)
            }
            if !directConfig.token.isEmpty && DirectNetworkConfig.constantTimeEqual(cookieValue, directConfig.token) {
                authenticated = true
            } else {
                recordAuthFailure(peerIP)
                if let retryAfter = rateLimitRetryAfter(peerIP) {
                    return rateLimitedResponse(retryAfter: retryAfter, clearCookie: true)
                }
                clearStaleCookie = true
            }
        }
        if request.path.hasPrefix("/api/"), !authenticated {
            var extra: [String: String] = [:]
            if clearStaleCookie { extra["Set-Cookie"] = makeClearDirectCookie() }
            return .error("Authentication required.", status: 401, authRequired: true, extraHeaders: extra)
        }

        let resp = await response(to: request, local: false, direct: true, origin: origin, clientIP: peerIP, hostHeader: host, inlineStatus: authenticated)
        if clearStaleCookie {
            var respHeaders = resp.headers
            respHeaders["set-cookie"] = makeClearDirectCookie()
            return HostResponse(status: resp.status, headers: respHeaders, body: resp.body, file: resp.file)
        }
        return resp
    }

    private func makeBootstrapResponse(base: HostResponse, path: String, token: String) -> HostResponse {
        let cookie = makeDirectCookie(token: token)
        if base.status == 200, base.headers["content-type"]?.lowercased().hasPrefix("text/html") == true {
            var respHeaders = base.headers
            respHeaders["cache-control"] = "no-store"
            respHeaders["set-cookie"] = cookie
            respHeaders["referrer-policy"] = "no-referrer"
            return HostResponse(status: base.status, headers: respHeaders, body: base.body)
        }
        let rawPath = path.isEmpty ? "/" : path
        let safePath = (rawPath.hasPrefix("/") && !rawPath.hasPrefix("//") && !rawPath.contains("\r") && !rawPath.contains("\n")) ? rawPath : "/"
        let target = safePath.addingPercentEncoding(withAllowedCharacters: .urlPathAllowed) ?? "/"
        return HostResponse(
            status: 302,
            headers: [
                "location": target,
                "cache-control": "no-store",
                "set-cookie": cookie,
                "x-frame-options": "DENY",
                "x-content-type-options": "nosniff"
            ]
        )
    }

    private func rateLimitRetryAfter(_ peerIP: String) -> Int? {
        let now = Date()
        let recentPeer = (authFailures[peerIP] ?? []).filter { now.timeIntervalSince($0) < Self.authWindowSeconds }
        authFailures[peerIP] = recentPeer.isEmpty ? nil : recentPeer

        guard recentPeer.count >= Self.authMaxFailures, let oldest = recentPeer.first else {
            return nil
        }
        let remaining = Int(ceil(Self.authWindowSeconds - now.timeIntervalSince(oldest)))
        return max(1, min(Int(Self.authWindowSeconds), remaining))
    }

    private func rateLimitedResponse(retryAfter: Int, clearCookie: Bool = false) -> HostResponse {
        var extra = ["Retry-After": String(retryAfter)]
        if clearCookie { extra["Set-Cookie"] = makeClearDirectCookie() }
        return .error(
            "Too many failed attempts. Try again in a minute.",
            status: 429,
            authRequired: true,
            extraHeaders: extra
        )
    }

    private func recordAuthFailure(_ peerIP: String) {
        let now = Date()
        if authFailures[peerIP] == nil && authFailures.count >= Self.authMaxTrackedPeers {
            for (ip, stamps) in authFailures {
                let kept = stamps.filter { now.timeIntervalSince($0) < Self.authWindowSeconds }
                authFailures[ip] = kept.isEmpty ? nil : kept
            }
            if authFailures.count >= Self.authMaxTrackedPeers,
               let oldestIP = authFailures.min(by: { ($0.value.last ?? .distantPast) < ($1.value.last ?? .distantPast) })?.key {
                authFailures.removeValue(forKey: oldestIP)
            }
        }
        var recent = (authFailures[peerIP] ?? []).filter { now.timeIntervalSince($0) < Self.authWindowSeconds }
        recent.append(now)
        authFailures[peerIP] = recent
    }

    private func clearAuthFailures(_ peerIP: String) {
        authFailures[peerIP] = nil
    }

    private func clearAllAuthFailures() {
        authFailures.removeAll()
    }

    private func handleDirectAuth(_ request: HTTPRequest, peerIP: String) async -> HostResponse {
        if let retryAfter = rateLimitRetryAfter(peerIP) {
            return rateLimitedResponse(retryAfter: retryAfter)
        }
        let body: Data
        do {
            body = try await request.readBodyData(maxBytes: 4096)
        } catch HTTPBodyError.payloadTooLarge {
            return .error("Request body too large.", status: 413, authRequired: true)
        } catch {
            return .error("Enter the passcode to connect.", status: 400, authRequired: true)
        }
        return completeDirectAuth(body: body, peerIP: peerIP)
    }

    private func completeDirectAuth(body: Data, peerIP: String) -> HostResponse {
        guard directConfig.enabled else {
            return .error("Direct access has expired.", status: 401, authRequired: true)
        }
        guard let dict = try? JSONObject.decode(body), let token = dict["token"] as? String else {
            return .error("Enter the passcode to connect.", status: 400, authRequired: true)
        }
        if let retryAfter = rateLimitRetryAfter(peerIP) {
            return rateLimitedResponse(retryAfter: retryAfter)
        }
        let candidate = token.trimmingCharacters(in: .whitespacesAndNewlines)
        guard DirectNetworkConfig.tokenMatches(candidate, expected: directConfig.token) else {
            recordAuthFailure(peerIP)
            return .error("Incorrect passcode.", status: 401, authRequired: true)
        }
        clearAuthFailures(peerIP)
        do {
            return try .json(["ok": true], status: 200, extraHeaders: [
                "Set-Cookie": makeDirectCookie(token: directConfig.token)
            ])
        } catch {
            return .error(error.localizedDescription, status: 500)
        }
    }

    private func extractDirectCookie(_ request: HTTPRequest) -> String? {
        guard let cookieHeader = request.headers["cookie"] else { return nil }
        for part in cookieHeader.split(separator: ";") {
            let trimmed = part.trimmingCharacters(in: .whitespaces)
            guard let eq = trimmed.firstIndex(of: "=") else { continue }
            if trimmed[..<eq] == Self.directCookieName {
                return String(trimmed[trimmed.index(after: eq)...])
            }
        }
        return nil
    }

    private func makeDirectCookie(token: String) -> String {
        "\(Self.directCookieName)=\(token); HttpOnly; SameSite=Lax; Path=/"
    }

    private func makeClearDirectCookie() -> String {
        "\(Self.directCookieName)=; HttpOnly; SameSite=Lax; Path=/; Max-Age=0"
    }

    private func originMatches(_ actual: String?, expected: String) -> Bool {
        guard let actual else { return false }
        return actual.lowercased() == expected.lowercased()
    }

    // MARK: - Shared File & API Handlers

    private nonisolated func handleFileUpload(_ request: HTTPRequest) async -> HostResponse {
        let filename = request.headers["x-filename"] ?? "file"
        let relativePath = request.headers["x-relative-path"]
        let transferId = request.headers["x-transfer-id"]
        let isDirectory = (request.headers["x-entry-type"] ?? "").lowercased() == "directory"
        let destination = (request.headers["x-destination"] ?? "downloads").lowercased()
        let destinationPath = request.headers["x-destination-path"]
        do {
            let (targetURL, handle, storedPath, releaseLease) = try await createUpload(filename, destination, relativePath, transferId, isDirectory, destinationPath)
            defer { releaseLease?() }
            var bytesWritten: Int64 = 0
            if isDirectory || handle == nil {
                while (try await request.nextBodyChunk()) != nil {}
                return try .json([
                    "name": targetURL.lastPathComponent,
                    "path": storedPath,
                    "destination": destination,
                    "size": 0
                ])
            }
            let fileHandle = handle!
            let writeThreshold = 65536
            var pending = Data()
            do {
                while let chunk = try await request.nextBodyChunk() {
                    try await pacer.pace(bytes: chunk.count)
                    let batch: Data
                    if pending.isEmpty && chunk.count >= writeThreshold {
                        batch = chunk
                    } else {
                        pending.append(chunk)
                        guard pending.count >= writeThreshold else { continue }
                        batch = pending
                        pending = Data()
                    }
                    try await HTTPFileIO.run { try fileHandle.write(contentsOf: batch) }
                    bytesWritten += Int64(batch.count)
                }
                let tail = pending
                try await HTTPFileIO.run {
                    if !tail.isEmpty { try fileHandle.write(contentsOf: tail) }
                    try fileHandle.close()
                }
                bytesWritten += Int64(tail.count)
            } catch {
                try? await HTTPFileIO.run {
                    try? fileHandle.close()
                    try FileManager.default.removeItem(at: targetURL)
                }
                throw error
            }
            return try .json([
                "name": targetURL.lastPathComponent,
                "path": storedPath,
                "destination": destination,
                "size": bytesWritten
            ])
        } catch let error as TailHTTPConnection.FramingError {
            return .error("Invalid HTTP request body.", status: error.status)
        } catch let error as PlatformError {
            return .error(error.localizedDescription, status: error.status)
        } catch {
            return .error(error.localizedDescription, status: 500)
        }
    }

    private nonisolated func handleFileDownload(_ request: HTTPRequest) async -> HostResponse {
        guard let token = request.query["token"], !token.isEmpty,
              let entry = await downloadLookup(token),
              let body = try? await HTTPFileIO.run({ try HTTPFileBody(url: entry.url) }) else {
            return .error("File is no longer available.", status: 404)
        }
        let encoded = entry.name.addingPercentEncoding(withAllowedCharacters: .urlPathAllowed) ?? "download"
        var asciiFallback = ""
        asciiFallback.reserveCapacity(entry.name.count)
        for ch in entry.name {
            asciiFallback.append(ch.isASCII && ch != "\"" ? ch : "_")
        }
        return HostResponse(
            status: 200,
            headers: [
                "content-type": "application/octet-stream",
                "cache-control": "no-store",
                "x-frame-options": "DENY",
                "content-disposition": "attachment; filename=\"\(asciiFallback)\"; filename*=UTF-8''\(encoded)"
            ],
            file: body
        )
    }

    private static func staticResource(for path: String) -> (file: String, mime: String)? {
        if path == "/" || path.hasPrefix("/display/") {
            return ("index.html", "text/html; charset=utf-8")
        }
        // The bundle ships flat, read-only web assets.
        let file = String(path.dropFirst())
        guard !file.contains("/") else { return nil }
        switch (file as NSString).pathExtension {
        case "js": return (file, "text/javascript")
        case "css": return (file, "text/css")
        case "svg": return (file, "image/svg+xml")
        case "webmanifest": return (file, "application/manifest+json")
        case "png": return (file, "image/png")
        case "webp": return (file, "image/webp")
        default: return nil
        }
    }

    private static func inlineStatusHTML(_ body: Data, statusJSON: Data) -> Data? {
        guard let html = String(data: body, encoding: .utf8),
              let range = html.range(of: "<script"),
              let json = String(data: statusJSON, encoding: .utf8) else { return nil }
        var script = "<script>window.__trInitialStatus="
        script.reserveCapacity(json.count + 48)
        for scalar in json.unicodeScalars {
            switch scalar.value {
            case 0x3C: script += "\\u003c"
            case 0x3E: script += "\\u003e"
            case 0x26: script += "\\u0026"
            case 0x2028: script += "\\u2028"
            case 0x2029: script += "\\u2029"
            default: script.unicodeScalars.append(scalar)
            }
        }
        script += ";</script>"
        var inlined = html
        inlined.insert(contentsOf: script, at: range.lowerBound)
        return inlined.data(using: .utf8)!
    }

    private func response(to request: HTTPRequest, local: Bool, direct: Bool, origin: String, clientIP: String?, hostHeader: String?, inlineStatus: Bool = true) async -> HostResponse {
        if request.path == "/api/files/upload" && request.method == "POST" {
            guard originMatches(request.headers["origin"], expected: origin) else {
                return .error("Open this action from TailRemote.", status: 403)
            }
            return await handleFileUpload(request)
        }
        if request.path == "/api/files/download" && request.method == "GET" {
            return await handleFileDownload(request)
        }
        if request.path.hasPrefix("/api/") {
            if request.method != "GET" && !originMatches(request.headers["origin"], expected: origin) {
                return .error("Open this action from TailRemote.", status: 403)
            }
            // JSON can encode each clipboard byte as a six-byte Unicode escape.
            let maxBytes = request.path == "/api/clipboard" ? (12 * 1024 * 1024 + 4096) : (512 * 1024)
            let token = direct ? directConfig.token : nil
            do {
                let input = HostRequest(
                    method: request.method,
                    path: request.path,
                    body: try await request.readBodyData(maxBytes: maxBytes),
                    local: local,
                    direct: direct,
                    directToken: token,
                    clientIP: clientIP,
                    hostHeader: hostHeader,
                    query: request.query
                )
                return try await handler(input)
            } catch HTTPBodyError.payloadTooLarge {
                return .error("Request body too large.", status: 413)
            } catch {
                return .error(error.localizedDescription, status: 400)
            }
        }

        guard request.method == "GET" || request.method == "HEAD" else {
            return .error("Method not supported.", status: 405)
        }
        guard let resource = Self.staticResource(for: request.path) else {
            return .error("Not found.", status: 404)
        }
        let url = webRoot.appendingPathComponent(resource.file)
        if let body = try? await HTTPFileIO.run({ try Data(contentsOf: url) }) {
            if resource.file == "index.html", request.method == "GET", inlineStatus,
               let statusResp = try? await handler(HostRequest(
                   method: "GET",
                   path: "/api/status",
                   body: Data(),
                   local: local,
                   direct: direct,
                   directToken: direct ? directConfig.token : nil,
                   clientIP: clientIP,
                   hostHeader: hostHeader
               )),
               statusResp.status == 200,
               let inlined = Self.inlineStatusHTML(body, statusJSON: statusResp.body) {
                return HostResponse(status: 200, type: resource.mime, body: inlined, extraHeaders: ["Cache-Control": "no-store"])
            }
            return HostResponse(status: 200, type: resource.mime, body: body)
        }
        if resource.file == "icon-180.png", let png = appleTouchIconProvider?() ?? Self.cachedAppleTouchIconPNG {
            return HostResponse(status: 200, type: "image/png", body: png, extraHeaders: [
                "Cache-Control": "public, max-age=86400"
            ])
        }
        return .error("Web resource not found.", status: 404)
    }
}
