#!/usr/bin/env ruby
# frozen_string_literal: true

# Compare complete, warm-cache invocations without a terminal or API request.
# Alternate the order so one executable doesn't always run first.
abort "usage: startup.rb STATIC PACKED" unless ARGV.length == 2

def elapsed_ms(app)
  start = Process.clock_gettime(Process::CLOCK_MONOTONIC)
  system(app, "--help", out: File::NULL, exception: true)
  (Process.clock_gettime(Process::CLOCK_MONOTONIC) - start) * 1000
end

5.times { ARGV.each { |app| elapsed_ms(app) } }
samples = ARGV.to_h { |app| [app, []] }
101.times do |i|
  order = i.even? ? ARGV : ARGV.reverse
  order.each { |app| samples[app] << elapsed_ms(app) }
end

puts "Warm --help, 101 launches per executable (includes process creation and exit)"
samples.each do |app, times|
  times.sort!
  printf "%s  %d bytes  median %.3f ms  p95 %.3f ms\n", app, File.size(app), times[50], times[95]
end
