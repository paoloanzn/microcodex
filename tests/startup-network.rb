#!/usr/bin/env ruby
# frozen_string_literal: true

# Time the real session startup through the first serve status. Model a
# matching release checksum only. Never download or execute an installer.
require "digest"
require "fileutils"
require "json"
require "open3"
require "socket"
require "tmpdir"
require "timeout"

abort "usage: startup-network.rb ORIGINAL PACKED" unless ARGV.length == 2

def now
  Process.clock_gettime(Process::CLOCK_MONOTONIC)
end

# Each endpoint accepts exactly one request per sample. Separate sockets
# let both delays run concurrently and expose accidental skipped requests.
def endpoint(path, body)
  server = TCPServer.new("127.0.0.1", 0)
  thread = Thread.new do
    client = server.accept
    begin
      request = client.gets("\r\n\r\n", 16_384)
      raise "unexpected request" unless request&.match?(path)
      sleep 0.1
      client.write("HTTP/1.1 200 OK\r\nContent-Length: #{body.bytesize}\r\nConnection: close\r\n\r\n#{body}")
    ensure
      client.close
    end
  end
  ["http://127.0.0.1:#{server.addr[1]}", thread, server]
end

def sample(dir, mode, digest)
  models = endpoint(%r{\AGET /models\?}, '{"models":[{"slug":"bench","context_window":100000}]}')
  release = endpoint(%r{\AGET /microcodex-[\w-]+\.sha256 }, digest + "\n") unless mode == :disabled
  env = {
    "HOME" => dir, "CODEX_HOME" => dir, "MICROCODEX_WORKSPACE_SNAPSHOTS" => "0",
    "MICROCODEX_API_ENDPOINT" => "#{models.first}/responses", "MICROCODEX_EFFORT" => nil,
    "MICROCODEX_RELEASES_URL" => release&.first, "MICROCODEX_FORCE_UPDATE_CHECK" => "1",
    "MICROCODEX_NO_UPDATE_CHECK" => mode == :serial ? nil : "1", "NO_PROXY" => "127.0.0.1",
    "no_proxy" => "127.0.0.1"
  }
  start = now
  if mode == :parallel
    # A speculative check may inform a later prompt. It can't replace the
    # already running binary. Join below so no work escapes the measurement.
    check = Thread.new do
      body, status = Open3.capture2(env, "curl", "-qfsS", "--max-time", "3",
                                    "#{release.first}/microcodex-bench.sha256")
      raise "checksum mismatch" unless status.success? && body.strip == Digest::SHA256.file("#{dir}/microcodex-bin").hexdigest
    end
  end
  ready = nil
  IO.popen(env, ["#{dir}/microcodex", "--model", "bench", "serve"], "r+", chdir: dir) do |app|
    while (line = app.gets)
      next unless JSON.parse(line)["event"] == "status"
      ready = now
      break
    end
    app.close_write
    app.read
  end
  raise "session did not start" unless ready && $?.success?
  check&.value
  [models, release].compact.each { |_, thread, _| thread.value }
  [(ready - start) * 1000, (now - start) * 1000]
ensure
  [models, release].compact.each do |_, thread, server|
    server.close
    thread.kill
  end
end

Dir.mktmpdir("microcodex-startup") do |dir|
  FileUtils.cp(File.expand_path("../launcher.sh", __dir__), "#{dir}/microcodex")
  File.write("#{dir}/auth.json", JSON.generate(auth_mode: "chatgpt", tokens: {
    id_token: "test-id", access_token: "test-access", refresh_token: "test-refresh", account_id: "test-account"
  }), perm: 0o600)
  apps = ARGV.map { |arg| File.absolute_path(arg) }
  modes = [:disabled, :serial, :parallel]
  samples = Hash.new { |hash, key| hash[key] = [] }
  7.times do |i|
    apps.product(modes).rotate(i).each do |app, mode|
      FileUtils.ln_sf(app, "#{dir}/microcodex-bin")
      samples[[app, mode]] << Timeout.timeout(10) { sample(dir, mode, Digest::SHA256.file(app).hexdigest) }
    end
  end
  puts "Two 100 ms loopback delays (models always, update when enabled), median of 7 runs"
  samples.each do |(app, mode), times|
    ready, total = times.transpose.map { |values| values.sort[3] }
    printf "%s %-8s  first status %.1f ms  all work through exit %.1f ms\n", app, mode, ready, total
  end
end
