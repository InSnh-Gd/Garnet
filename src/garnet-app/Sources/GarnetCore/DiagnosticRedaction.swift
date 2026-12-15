import Foundation

/// Inputs describing the local host identity used during diagnostic and crash-report redaction.
/// All fields are injectable so unit tests can exercise deterministic redaction without depending
/// on the build machine's actual username or hostname.
public struct DiagnosticRedactionContext: Equatable {
    public let homeDirectories: [String]
    public let usernames: [String]
    public let hostnames: [String]

    public init(
        homeDirectories: [String] = [],
        usernames: [String] = [],
        hostnames: [String] = []
    ) {
        self.homeDirectories = homeDirectories
        self.usernames = usernames
        self.hostnames = hostnames
    }

    public static var current: DiagnosticRedactionContext {
        let env = ProcessInfo.processInfo.environment
        var homes: [String] = []
        let home = NSHomeDirectory()
        if !home.isEmpty && home != "/" {
            homes.append(home)
        }

        var users: [String] = []
        let activeUser = NSUserName()
        if !activeUser.isEmpty {
            users.append(activeUser)
        }
        if let procUser = env["USER"], !procUser.isEmpty, !users.contains(procUser) {
            users.append(procUser)
        }
        if let sudoUser = env["SUDO_USER"], !sudoUser.isEmpty, !users.contains(sudoUser) {
            users.append(sudoUser)
        }

        var hosts: [String] = []
        let hostName = ProcessInfo.processInfo.hostName
        if !hostName.isEmpty {
            hosts.append(hostName)
        }
        return DiagnosticRedactionContext(
            homeDirectories: homes,
            usernames: users,
            hostnames: hosts
        )
    }
}

/// Pure text scrubber for exported Garnet diagnostic archives and crash reports.
/// Automatically removes local usernames, `/Users/<name>` paths, hostnames, hardware serial
/// numbers/UUIDs, crash reporter keys, and private LAN IP addresses while preserving valid
/// JSON syntax and non-identifying system values (such as `/Users/Shared`, loopback `127.0.0.1`,
/// and OS version numbers).
public enum DiagnosticRedaction {
    private static let genericUsernames: Set<String> = [
        "root", "admin", "user", "shared", "nobody", "daemon", "mobile",
        "garnet", "kernel", "system", "windowserver", "guest", "runner", "build"
    ]

    private static let genericHostnames: Set<String> = [
        "localhost", "mac", "local", "lan", "home", "host", "darwin", "macos", "garnet"
    ]

    private static let userPathRegex = try? NSRegularExpression(
        pattern: #"/Users/(?!Shared(?:/|$|\s|"|')|<USER>(?:/|$|\s|"|'))[^/\s"'<>]+"#
    )
    private static let escapedUserPathRegex = try? NSRegularExpression(
        pattern: #"\\/Users\\/(?!Shared(?:\\/|$|\s|"|')|<USER>(?:\\/|$|\s|"|'))[^/\\\s"'<>]+"#
    )
    private static let unameHostRegex = try? NSRegularExpression(
        pattern: #"(?m)^(Darwin\s+)(?!<HOST>\b)([^\s]+)(\s+\d+\.)"#
    )
    private static let jsonHostRegex = try? NSRegularExpression(
        pattern: ##"(?i)("(?:hostName|hostname|computerName|localHostName)"\s*:\s*")[^"]*(")"##
    )
    private static let headerHostRegex = try? NSRegularExpression(
        pattern: #"(?im)^(\s*(?:Host|Computer Name|Local Host Name)\s*:\s*)(?!<HOST>\s*$).+$"#
    )
    private static let localFqdnRegex = try? NSRegularExpression(
        pattern: #"(?i)(?<![A-Za-z0-9-])(?!localhost\b)[A-Za-z0-9](?:[A-Za-z0-9-]{0,61}[A-Za-z0-9])?\.(?:local|lan|home\.arpa)(?![A-Za-z0-9-])"#
    )
    private static let crashReportFilenameHostRegex = try? NSRegularExpression(
        pattern: #"(?i)(_\d{4}-\d{2}-\d{2}-\d{6}_)(?!<HOST>(?:\.|$))([A-Za-z0-9][A-Za-z0-9-]{1,62})(?=\.(?:[A-Za-z0-9_.-]+\.)?(?:spin|ips|crash|panic|diag|hang|gpuRestart|wakeups_resource|cpu_resource|diskwrites_resource)\b)"#
    )
    private static let jsonSensitiveIdRegex = try? NSRegularExpression(
        pattern: ##"(?i)("(?:crashReporterKey|deviceId|device_id|hardwareUUID|hardware_uuid|platformUUID|platform_uuid|serialNumber|serial_number|systemUUID|bootUUID|incident_id|os_train_uuid|IOPlatformSerialNumber|IOPlatformUUID)"\s*:\s*")[^"]*(")"##
    )
    private static let anonUuidRegex = try? NSRegularExpression(
        pattern: #"(?i)(Anonymous\s+UUID\s*:\s*)\S+"#
    )
    private static let ipv4TokenRegex = try? NSRegularExpression(
        pattern: #"(?<![0-9.])(\d{1,3})\.(\d{1,3})\.(\d{1,3})\.(\d{1,3})(?![0-9.])"#
    )
    private static let privateIpv6Regex = try? NSRegularExpression(
        pattern: #"(?i)(?<![0-9A-Fa-f:])(?:fe[89ab][0-9a-f]|f[cd][0-9a-f]{2}):(?:[0-9a-f]{0,4}:){1,6}[0-9a-f]{0,4}(?:%[A-Za-z0-9_.-]+)?(?![0-9A-Fa-f:])"#
    )

    public static func redact(
        _ raw: String,
        context: DiagnosticRedactionContext = .current
    ) -> String {
        var text = raw

        // 1. Explicit home directories and /Users/<name> paths (raw and JSON-escaped).
        for home in context.homeDirectories where !home.isEmpty && home != "/" {
            text = text.replacingOccurrences(of: home, with: "/Users/<USER>")
        }
        for user in context.usernames where !user.isEmpty && user != "root" && user != "Shared" {
            text = text.replacingOccurrences(of: "/Users/\(user)", with: "/Users/<USER>")
        }
        if let regex = userPathRegex {
            let range = NSRange(text.startIndex..<text.endIndex, in: text)
            text = regex.stringByReplacingMatches(in: text, range: range, withTemplate: "/Users/<USER>")
        }
        if let escapedRegex = escapedUserPathRegex {
            let range = NSRange(text.startIndex..<text.endIndex, in: text)
            let replacement = NSRegularExpression.escapedTemplate(for: #"\/Users\/<USER>"#)
            text = escapedRegex.stringByReplacingMatches(in: text, range: range, withTemplate: replacement)
        }

        // 2. Hostnames (uname -a, structured fields, mDNS/LAN FQDNs, and active local hostnames).
        if let regex = unameHostRegex {
            let range = NSRange(text.startIndex..<text.endIndex, in: text)
            text = regex.stringByReplacingMatches(in: text, range: range, withTemplate: "$1<HOST>$3")
        }
        if let regex = jsonHostRegex {
            let range = NSRange(text.startIndex..<text.endIndex, in: text)
            text = regex.stringByReplacingMatches(in: text, range: range, withTemplate: "$1<HOST>$2")
        }
        if let regex = headerHostRegex {
            let range = NSRange(text.startIndex..<text.endIndex, in: text)
            text = regex.stringByReplacingMatches(in: text, range: range, withTemplate: "$1<HOST>")
        }
        if let regex = localFqdnRegex {
            let range = NSRange(text.startIndex..<text.endIndex, in: text)
            text = regex.stringByReplacingMatches(in: text, range: range, withTemplate: "<HOST>")
        }
        if let regex = crashReportFilenameHostRegex {
            let range = NSRange(text.startIndex..<text.endIndex, in: text)
            text = regex.stringByReplacingMatches(in: text, range: range, withTemplate: "$1<HOST>")
        }
        for hostCandidate in expandedHostTokens(from: context.hostnames) {
            let escaped = NSRegularExpression.escapedPattern(for: hostCandidate)
            if let regex = try? NSRegularExpression(
                pattern: #"(?i)(?<![A-Za-z0-9-])"# + escaped + #"(?![A-Za-z0-9-])"#
            ) {
                let range = NSRange(text.startIndex..<text.endIndex, in: text)
                text = regex.stringByReplacingMatches(in: text, range: range, withTemplate: "<HOST>")
            }
        }

        // 3. Standalone local usernames outside /Users/<name> paths.
        for user in context.usernames {
            let trimmed = user.trimmingCharacters(in: .whitespacesAndNewlines)
            guard trimmed.count >= 3, !genericUsernames.contains(trimmed.lowercased()) else {
                continue
            }
            let escaped = NSRegularExpression.escapedPattern(for: trimmed)
            if let regex = try? NSRegularExpression(
                pattern: #"(?<![A-Za-z0-9_.-])"# + escaped + #"(?![A-Za-z0-9_.-])"#
            ) {
                let range = NSRange(text.startIndex..<text.endIndex, in: text)
                text = regex.stringByReplacingMatches(in: text, range: range, withTemplate: "<USER>")
            }
        }

        // 4. Hardware serial numbers, hardware/platform/anonymous UUIDs, and crash reporter keys.
        if let regex = jsonSensitiveIdRegex {
            let range = NSRange(text.startIndex..<text.endIndex, in: text)
            text = regex.stringByReplacingMatches(in: text, range: range, withTemplate: "$1[REDACTED]$2")
        }
        if let regex = anonUuidRegex {
            let range = NSRange(text.startIndex..<text.endIndex, in: text)
            text = regex.stringByReplacingMatches(in: text, range: range, withTemplate: "$1[REDACTED]")
        }
        let outLines = text.components(separatedBy: .newlines).map { line -> String in
            let lower = line.trimmingCharacters(in: .whitespaces).lowercased()
            if lower.contains("\"[redacted]\"") {
                return line
            }
            if lower.contains("ioplatformserialnumber")
                || lower.contains("ioplatformuuid")
                || lower.contains("serial-number")
                || lower.contains("hardware uuid:")
                || lower.contains("provisioning udid:")
                || lower.contains("serial number (system):")
                || lower.contains("system uuid:")
                || lower.contains("board serial number:")
                || lower.contains("\"mlb\"") {
                return "  [REDACTED HARDWARE IDENTIFIER]"
            }
            return line
        }
        text = outLines.joined(separator: "\n")

        // 5. Private LAN IPv4 (RFC 1918, link-local, CGNAT) and private IPv6 (link-local, ULA).
        text = redactPrivateIPv4(text)
        if let regex = privateIpv6Regex {
            let range = NSRange(text.startIndex..<text.endIndex, in: text)
            text = regex.stringByReplacingMatches(in: text, range: range, withTemplate: "<PRIVATE_IP>")
        }

        return text
    }

    public static func isPrivateLANIPv4(octets o0: UInt8, _ o1: UInt8, _ o2: UInt8, _ o3: UInt8) -> Bool {
        _ = o2
        _ = o3
        if o0 == 10 { return true }
        if o0 == 172 && o1 >= 16 && o1 <= 31 { return true }
        if o0 == 192 && o1 == 168 { return true }
        if o0 == 169 && o1 == 254 { return true }
        if o0 == 100 && o1 >= 64 && o1 <= 127 { return true }
        return false
    }

    private static func bonjourHostVariant(from raw: String) -> String? {
        let stripped = raw
            .replacingOccurrences(of: "'", with: "")
            .replacingOccurrences(of: "\u{2019}", with: "")
        var out = ""
        var prevDash = false
        for scalar in stripped.unicodeScalars {
            if CharacterSet.whitespacesAndNewlines.contains(scalar) || scalar == "-" {
                if !out.isEmpty && !prevDash {
                    out.append("-")
                    prevDash = true
                }
            } else if CharacterSet.alphanumerics.contains(scalar) {
                out.unicodeScalars.append(scalar)
                prevDash = false
            }
        }
        while out.hasSuffix("-") {
            out.removeLast()
        }
        return out.count >= 3 ? out : nil
    }

    private static func expandedHostTokens(from rawHosts: [String]) -> [String] {
        var tokens: [String] = []
        var seen: Set<String> = []
        func add(_ raw: String) {
            let trimmed = raw.trimmingCharacters(in: .whitespacesAndNewlines)
            let key = trimmed.lowercased()
            guard trimmed.count >= 3, !genericHostnames.contains(key), !seen.contains(key) else {
                return
            }
            seen.insert(key)
            tokens.append(trimmed)
        }
        for host in rawHosts {
            add(host)
            let shortHost: String
            if let dot = host.firstIndex(of: ".") {
                shortHost = String(host[..<dot])
                add(shortHost)
            } else {
                shortHost = host
            }
            if let bonjour = bonjourHostVariant(from: shortHost) {
                add(bonjour)
            }
        }
        // Replace longer FQDNs before their short hostname prefix.
        return tokens.sorted { $0.count > $1.count }
    }

    private static func redactPrivateIPv4(_ text: String) -> String {
        guard let regex = ipv4TokenRegex else { return text }
        let ns = text as NSString
        let matches = regex.matches(in: text, range: NSRange(location: 0, length: ns.length))
        guard !matches.isEmpty else { return text }

        let mutable = NSMutableString(string: text)
        for match in matches.reversed() {
            guard match.numberOfRanges == 5,
                  let o0 = UInt8(ns.substring(with: match.range(at: 1))),
                  let o1 = UInt8(ns.substring(with: match.range(at: 2))),
                  let o2 = UInt8(ns.substring(with: match.range(at: 3))),
                  let o3 = UInt8(ns.substring(with: match.range(at: 4))),
                  isPrivateLANIPv4(octets: o0, o1, o2, o3) else {
                continue
            }
            mutable.replaceCharacters(in: match.range, with: "<PRIVATE_IP>")
        }
        return mutable as String
    }
}
