#!/usr/bin/env ruby
# Export the exact, platform-evaluated inputs of frozen installed Homebrew recipes.
require "digest"
require "fileutils"
require "json"
require "open-uri"
require "optparse"
require "pathname"

options = {plan_only: false}
OptionParser.new do |parser|
  %i[specs api_metadata output manifest arch source_id run_id].each do |name|
    parser.on("--#{name.to_s.tr('_', '-')} VALUE") { |value| options[name] = value }
  end
  parser.on("--plan-only", "Evaluate frozen recipes and emit a download plan without fetching tarballs") { options[:plan_only] = true }
end.parse!
abort "missing arguments" unless options.values_at(:specs, :api_metadata, :output, :manifest, :arch, :source_id, :run_id).all?
abort "invalid architecture" unless %w[arm64 x86_64].include?(options[:arch])
abort "invalid source identity" unless options[:source_id].match?(/\A[0-9a-f]{40}\z/) && options[:run_id].match?(/\A\d+\z/)

root = Pathname(options[:output]).expand_path
root.mkpath
api_metadata = JSON.parse(Pathname(options[:api_metadata]).read)

def file_sha(path)
  Digest::SHA256.file(path).hexdigest
end

def safe(value)
  abort "unsafe formula input identity" unless value.match?(/\A[A-Za-z0-9@+_.-]+\z/)
  value
end

def download_resource(downloadable)
  downloadable.respond_to?(:resource) && downloadable.resource ? downloadable.resource : downloadable
end

def download_checksum(downloadable)
  target = download_resource(downloadable)
  value = if target.respond_to?(:checksum) && target.checksum
            target.checksum
          elsif downloadable.respond_to?(:checksum) && downloadable.checksum
            downloadable.checksum
          end
  value&.hexdigest
end

def immutable_revision(downloadable)
  target = download_resource(downloadable)
  specs = target.respond_to?(:specs) && target.specs.is_a?(Hash) ? target.specs :
          (downloadable.respond_to?(:specs) && downloadable.specs.is_a?(Hash) ? downloadable.specs : {})
  revision = specs[:revision] || specs["revision"]
  return revision if revision.to_s.match?(/\A[0-9a-f]{40}\z/)
  url = target.respond_to?(:url) && target.url ? target.url.to_s :
        (downloadable.respond_to?(:url) ? downloadable.url.to_s : "")
  match = url.match(%r{/(?:commit|raw)/([0-9a-f]{40})(?:[/.?]|\z)})
  match && match[1]
end

def urls(downloadable)
  target = download_resource(downloadable)
  values = []
  values << target.url.to_s if target.respond_to?(:url) && target.url
  values << downloadable.url.to_s if downloadable.respond_to?(:url) && downloadable.url
  values.concat(target.mirrors.map(&:to_s)) if target.respond_to?(:mirrors)
  values.concat(downloadable.mirrors.map(&:to_s)) if downloadable.respond_to?(:mirrors)
  values.reject(&:empty?).uniq
end

def materialize(downloadable, destination, formula, version, input_id)
  checksum = download_checksum(downloadable)
  revision = immutable_revision(downloadable)
  segment = safe(input_id.gsub(":", "-"))
  directory = destination / "source-cache" / safe(formula) / safe(version) / segment
  directory.mkpath
  source_urls = urls(downloadable)
  cached = nil
  begin
    downloadable.fetch
    cached = Pathname(downloadable.cached_download).expand_path
    abort "Homebrew input was not fetched: #{formula} #{input_id}" unless cached.exist?
  rescue StandardError
    raise unless checksum&.match?(/\A[0-9a-f]{64}\z/)
    ext = downloadable.url.to_s[/\.(?:tar\.(?:gz|bz2|xz|zst)|tgz|tbz2|txz|zip)\z/i] || ""
    mirror = "https://mirror.spack.io/_source-cache/archive/#{checksum[0, 2]}/#{checksum}#{ext}"
    name = File.basename(URI.parse(downloadable.url.to_s).path.to_s)
    target = directory / (name.empty? || name == "/" ? "source#{ext}" : name)
    URI.open(mirror, "rb", open_timeout: 30, read_timeout: 120) { |source| target.open("wb") { |sink| IO.copy_stream(source, sink) } }
    abort "Homebrew checksum differs: #{formula} #{input_id}" if file_sha(target) != checksum
    source_urls = (source_urls + [mirror]).uniq
    kind = input_id.start_with?("patch:") ? "external-patch" : "archive"
    return {"id" => input_id, "kind" => kind, "urls" => source_urls,
            "checksum" => {"algorithm" => "sha256", "value" => checksum},
            "revision" => revision,
            "payload" => {"path" => target.relative_path_from(destination).to_s,
                          "sha256" => file_sha(target), "size" => target.size}}
  end
  if cached.directory?
    abort "mutable VCS input: #{formula} #{input_id}" unless revision
    actual = `git -C #{cached.to_s.shellescape} rev-parse HEAD`.strip
    abort "VCS revision differs: #{formula} #{input_id}" unless $?.success? && actual == revision
    system("git", "-C", cached.to_s, "cat-file", "-e", "#{revision}:.gitmodules", out: File::NULL, err: File::NULL)
    abort "VCS submodules require explicit closure support: #{formula} #{input_id}" if $?.success?
    target = directory / "source.tar"
    abort "git archive failed" unless system("git", "-C", cached.to_s, "archive", "--format=tar", "--output", target.to_s, revision)
    kind = "vcs"
  else
    abort "special Homebrew input" unless cached.file?
    target = directory / (cached.basename.to_s.empty? ? "source" : cached.basename.to_s)
    FileUtils.copy_file(cached, target)
    abort "Homebrew checksum differs: #{formula} #{input_id}" if checksum && file_sha(target) != checksum
    abort "mutable unchecked input: #{formula} #{input_id}" unless checksum || revision
    kind = input_id.start_with?("patch:") ? "external-patch" : "archive"
  end
  {"id" => input_id, "kind" => kind, "urls" => source_urls,
   "checksum" => checksum && {"algorithm" => "sha256", "value" => checksum},
   "revision" => revision,
   "payload" => {"path" => target.relative_path_from(destination).to_s,
                 "sha256" => file_sha(target), "size" => target.size}}
end

def materialize_local_patch(patch, metadata, destination, formula, version, input_id)
  path = patch.file.to_s
  checksum = metadata.fetch("local_patch_checksums", {}).fetch(path, nil)
  revision = metadata["tap_git_head"]
  tap = metadata["tap"]
  abort "unbound local patch: #{formula} #{path}" unless checksum&.match?(/\A[0-9a-f]{64}\z/) && revision&.match?(/\A[0-9a-f]{40}\z/) && tap == "homebrew/core"
  abort "unsafe local patch path" if path.start_with?("/") || Pathname(path).each_filename.any? { |part| part == ".." }
  url = "https://raw.githubusercontent.com/Homebrew/homebrew-core/#{revision}/#{path}"
  directory = destination / "source-cache" / safe(formula) / safe(version) / safe(input_id.gsub(":", "-"))
  directory.mkpath; target = directory / Pathname(path).basename
  URI.open(url, "rb", open_timeout: 30, read_timeout: 120) { |source| target.open("wb") { |sink| IO.copy_stream(source, sink) } }
  abort "local patch checksum differs" unless file_sha(target) == checksum
  {"id" => input_id, "kind" => "local-patch", "urls" => [url],
   "checksum" => {"algorithm" => "sha256", "value" => checksum}, "revision" => revision,
   "payload" => {"path" => target.relative_path_from(destination).to_s,
                 "sha256" => checksum, "size" => target.size}}
end

require "shellwords"
require "thread"
rows = Pathname(options[:specs]).read.lines.filter_map do |line|
  next if line.strip.empty?
  formula, version, usages, recipe = line.chomp.split("\t", 4)
  abort "invalid frozen formula specification" unless recipe
  [safe(formula), safe(version), usages.split(",").sort.uniq, Pathname(recipe).expand_path]
end
abort "empty frozen formula specification" if rows.empty?

seen = {}
prepared = rows.sort_by { |row| row[0, 2] }.map do |formula, version, usages, recipe|
  identity = "#{formula}|#{version}"
  abort "duplicate frozen formula identity" if seen[identity]
  seen[identity] = true
  before = file_sha(recipe)
  metadata = api_metadata.fetch(formula, {})
  loaded = Formulary.respond_to?(:from_path) ? Formulary.from_path(recipe) : Formulary.factory(recipe)
  abort "frozen recipe identity differs: expected #{formula}|#{version}, got #{loaded.name}|#{loaded.pkg_version}" \
    unless loaded.name == formula && loaded.pkg_version.to_s == version
  api_version = metadata.dig("versions", "stable")
  api_checksum = metadata.dig("urls", "stable", "checksum")
  loaded_checksum = loaded.stable.checksum&.hexdigest
  has_local_patch = loaded.patchlist.any? { |patch| patch.class.name == "LocalPatch" }
  abort "Homebrew API local-patch identity differs: #{formula}" \
    if has_local_patch && (api_version != loaded.version.to_s || api_checksum != loaded_checksum)
  recipe_copy = root / "recipes" / formula / version / "formula.rb"
  recipe_copy.dirname.mkpath
  FileUtils.copy_file(recipe, recipe_copy)
  jobs = [[:download, loaded.stable, "primary"]]
  loaded.resources.sort_by(&:name).each do |resource|
    jobs << [:download, resource, "resource:#{safe(resource.name)}"]
  end
  loaded.patchlist.each_with_index do |patch, index|
    if patch.class.name == "DATAPatch"
      value = patch.contents.to_s
      jobs << [:embedded_patch, {"id" => "patch:#{index}", "kind" => "embedded-patch",
                                 "strip" => patch.strip.to_s, "embedded_sha256" => Digest::SHA256.hexdigest(value)}]
    elsif patch.class.name == "LocalPatch"
      jobs << [:local_patch, patch, metadata, "patch:#{index}"]
    elsif patch.respond_to?(:fetch)
      jobs << [:download, patch, "patch:#{index}"]
    else
      abort "unsupported patch type: #{patch.class}"
    end
  end
  {identity: identity, formula: formula, version: version, usages: usages,
   recipe: recipe, recipe_copy: recipe_copy, before: before,
   dependencies: loaded.deps.map(&:name).sort.uniq,
   jobs: jobs, inputs: Array.new(jobs.length)}
end

def vcs_download?(downloadable)
  target = download_resource(downloadable)
  if target.respond_to?(:download_strategy)
    begin
      return true if target.download_strategy.to_s.include?("Git")
    rescue ArgumentError, NoMethodError
    end
  end
  specs = target.respond_to?(:specs) && target.specs.is_a?(Hash) ? target.specs :
          (downloadable.respond_to?(:specs) && downloadable.specs.is_a?(Hash) ? downloadable.specs : {})
  using = specs[:using] || specs["using"]
  return true if using.to_s.downcase.include?("git")
  url = target.respond_to?(:url) && target.url ? target.url.to_s :
        (downloadable.respond_to?(:url) ? downloadable.url.to_s : "")
  url.end_with?(".git")
end

def plan_download(downloadable, input_id)
  checksum = download_checksum(downloadable)
  revision = immutable_revision(downloadable)
  abort "mutable unchecked input: #{input_id}" unless checksum || revision
  source_urls = urls(downloadable)
  is_vcs = vcs_download?(downloadable)
  kind = is_vcs ? "vcs" : (input_id.start_with?("patch:") ? "external-patch" : "archive")
  {"id" => input_id, "kind" => kind, "urls" => source_urls,
   "checksum" => checksum && {"algorithm" => "sha256", "value" => checksum},
   "revision" => revision}
end

def plan_local_patch(patch, metadata, formula, input_id)
  path = patch.file.to_s
  checksum = metadata.fetch("local_patch_checksums", {}).fetch(path, nil)
  revision = metadata["tap_git_head"]
  tap = metadata["tap"]
  abort "unbound local patch: #{formula} #{path}" unless checksum&.match?(/\A[0-9a-f]{64}\z/) && revision&.match?(/\A[0-9a-f]{40}\z/) && tap == "homebrew/core"
  abort "unsafe local patch path" if path.start_with?("/") || Pathname(path).each_filename.any? { |part| part == ".." }
  url = "https://raw.githubusercontent.com/Homebrew/homebrew-core/#{revision}/#{path}"
  {"id" => input_id, "kind" => "local-patch", "urls" => [url],
   "checksum" => {"algorithm" => "sha256", "value" => checksum}, "revision" => revision,
   "filename" => Pathname(path).basename.to_s}
end

if options[:plan_only]
  prepared.each do |entry|
    entry[:jobs].each_with_index do |job, input_index|
      entry[:inputs][input_index] = case job[0]
      when :embedded_patch then job[1]
      when :local_patch then plan_local_patch(job[1], job[2], entry[:formula], job[3])
      else plan_download(job[1], job[2])
      end
    end
  end
  formulas = prepared.map do |entry|
    abort "frozen recipe changed during export" unless file_sha(entry[:recipe]) == entry[:before] && file_sha(entry[:recipe_copy]) == entry[:before]
    {"id" => entry[:identity], "formula" => entry[:formula], "version" => entry[:version], "usage" => entry[:usages],
     "recipe" => {"path" => entry[:recipe_copy].relative_path_from(root).to_s, "sha256" => entry[:before], "size" => entry[:recipe_copy].size},
     "dependencies" => entry[:dependencies], "inputs" => entry[:inputs]}
  end
  plan = {"schema" => 2, "plan_only" => true, "arch" => options[:arch], "source_id" => options[:source_id],
          "run_id" => options[:run_id], "brew_version" => HOMEBREW_VERSION, "formulas" => formulas}
  Pathname(options[:manifest]).write(JSON.pretty_generate(plan) + "\n")
  exit 0
end

work = Queue.new
prepared.each_with_index do |entry, formula_index|
  entry[:jobs].each_with_index do |job, input_index|
    if job[0] == :embedded_patch
      entry[:inputs][input_index] = job[1]
    else
      work << [formula_index, input_index, job]
    end
  end
end

cache_locks_guard = Mutex.new
cache_locks = {}
error_guard = Mutex.new
first_error = nil
worker_count = [4, work.length].min
workers = Array.new(worker_count) do
  Thread.new do
    loop do
      item = begin
        work.pop(true)
      rescue ThreadError
        break
      end
      break if error_guard.synchronize { !first_error.nil? }
      formula_index, input_index, job = item
      entry = prepared[formula_index]
      begin
        result = if job[0] == :local_patch
          materialize_local_patch(job[1], job[2], root, entry[:formula], entry[:version], job[3])
        else
          downloadable = job[1]
          lock_key = downloadable.respond_to?(:cached_download) ? downloadable.cached_download.to_s : "#{formula_index}:#{input_index}"
          lock = cache_locks_guard.synchronize { cache_locks[lock_key] ||= Mutex.new }
          lock.synchronize { materialize(downloadable, root, entry[:formula], entry[:version], job[2]) }
        end
        entry[:inputs][input_index] = result
      rescue Exception => error
        error_guard.synchronize { first_error ||= error }
        break
      end
    end
  end
end
workers.each(&:join)
raise first_error if first_error

formulas = prepared.map do |entry|
  abort "frozen recipe changed during export" unless file_sha(entry[:recipe]) == entry[:before] && file_sha(entry[:recipe_copy]) == entry[:before]
  {"id" => entry[:identity], "formula" => entry[:formula], "version" => entry[:version], "usage" => entry[:usages],
   "recipe" => {"path" => entry[:recipe_copy].relative_path_from(root).to_s, "sha256" => entry[:before], "size" => entry[:recipe_copy].size},
   "dependencies" => entry[:dependencies], "inputs" => entry[:inputs]}
end

manifest = {"schema" => 2, "arch" => options[:arch], "source_id" => options[:source_id],
            "run_id" => options[:run_id], "brew_version" => HOMEBREW_VERSION,
            "formulas" => formulas}
Pathname(options[:manifest]).write(JSON.pretty_generate(manifest) + "\n")
