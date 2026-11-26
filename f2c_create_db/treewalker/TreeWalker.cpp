// SPDX-License-Identifier: GPL-2.0-only

#include <filesystem>
#include <fstream>
#include <iostream>
#include <string_view>
#include <utility>

#include <sl/helpers/Color.h>
#include <sl/helpers/Exception.h>
#include <sl/helpers/String.h>
#include <sl/helpers/Views.h>
#include <sl/kerncvs/CollectConfigs.h>
#include <sl/kerncvs/SupportedConf.h>

#include "../parser/make/EntryVisitor.h"
#include "TreeWalker.h"
#include "../Verbose.h"

using namespace TW;
using Clr = SlHelpers::Color;
using RunEx = SlHelpers::RuntimeException;
using SlHelpers::raise;

std::vector<std::string> TreeWalker::getVariable(const std::string &id) const
{
	if (auto r = m_vars.equal_range(id); r.first != r.second) {
		std::vector<std::string> res;
		res.reserve(std::distance(r.first, r.second));

		std::transform(r.first, r.second, std::back_inserter(res),
			       [](const auto &pair) {
				       return pair.second;
			       });
		return res;
	}

	return {};
}

void TreeWalker::forEachSubDir(const std::filesystem::path &dir,
			       const std::function<void(const std::filesystem::path &entry)> &CB)
{
	try {
		for (const auto &entry: std::filesystem::directory_iterator{dir})
			if (entry.is_directory())
				CB(entry.path());
	} catch (const std::filesystem::filesystem_error &e) {
		Clr(std::cerr, Clr::RED) << __func__ << ": " << e.what();
	}
}

void TreeWalker::addDefaultKernelFiles(CondStack s, const std::filesystem::path &start)
{
	// skip these
	m_skipMakefiles.emplace(start/"scripts/Kbuild.include");
	m_skipMakefiles.emplace(start/"scripts/Makefile.gcc-plugins");

	// start with top-level Makefile
	appendToWalk(s, start/"Makefile");
	// and it includes Kbuild
	appendToWalk(s, start/"Kbuild");

	forEachSubDir(start/"arch", [this](const std::filesystem::path &path) {
		archs.emplace_back(path.stem());
	});

	forEachSubDir(start/"arch/arm", [this, &s](const std::filesystem::path &path) {
		static constexpr const std::string_view lookingFor[] { "mach-", "plat-" };
		const auto stem = path.stem().string();
		for (const auto &lf: lookingFor)
			if (stem.starts_with(lf)) {
				auto makefile = path/"Makefile";
				if (std::filesystem::exists(makefile))
					appendToWalk(s, std::move(makefile));
			}
	});

	auto s390Boot = start/"arch/s390/boot/Makefile";
	if (std::filesystem::exists(s390Boot))
		appendToWalk(std::move(s), std::move(s390Boot));
}

TreeWalker::TreeWalker(F2C::F2CSQLConn &sql, const SlKernCVS::SupportedConf &supp,
		       const std::string &branch, const std::filesystem::path &start,
		       const Kconfig::Config::Configs &configs,
		       const F2C::EnabledConfigMap &enabledConfigs) :
	m_supp(supp), m_configs(configs), m_enabledConfigs(enabledConfigs),
	m_makeVisitor(sql, branch), start(start)
{
	CondStack s { "y" };

	if (std::filesystem::exists(start/"Documentation"))
		addDefaultKernelFiles(std::move(s), start);
	else
		addDirectory(start, std::move(s), start);
}

void TreeWalker::addTargetEntry(CondStack s,
				const std::filesystem::path &objPath,
				std::string cond,
				const std::string &entry)
{
	if (F2C::verbose > 1)
		std::cout << __func__ << ": cond=" << cond << " e=" << entry << '\n';

	s.emplace_back(std::move(cond));
	auto module = objPath;
	module.replace_extension();
	handleObject(std::move(s), objPath.parent_path() / entry, std::move(module));
}

/**
 * @brief Find sources for \p objPath
 *
 * @param s Condition stack
 * @param objPath Object to find sources of
 * @return true on success
 *
 * \p objPath (module) is composed of more sources, so the AST needs to be
 * walked recursively to find all the sources.
 */
bool TreeWalker::tryHandleTarget(CondStack s, const std::filesystem::path &objPath)
{
	auto lookingFor = objPath.stem().string() + "-";

	if (F2C::verbose > 1) {
		std::cout << __func__ << ": obj=" << objPath << " lookingFor=" <<
			     lookingFor << " cond=[";
		for (const auto &e: s)
			std::cout << e << ",";
		std::cout << "]\n";
	}

	bool found = false;

	class TargetVisitor : public MP::EntryVisitor {
	public:
		TargetVisitor(TreeWalker &TW, CondStack &s,
			      const std::filesystem::path &objPath,
			      std::string_view lookingFor, bool &found)
			: TW(TW), s(s), objPath(objPath), lookingFor(lookingFor), found(found) {}

		virtual std::any isInteresting(const std::string &lhs) const override {
			if (!lhs.starts_with(lookingFor))
				return std::any();
			if (F2C::verbose > 1)
				std::cout << "\tSAME PREFIX: " << lookingFor << " == " << lhs << '\n';
			if (lhs[lookingFor.length()] == '$') {
				if (F2C::verbose > 1)
					std::cout << "\t\tMATCH1\n";
				return true;
			}
			for (const auto &s: { "y", "m", "objs" }) {
				if (F2C::verbose > 1)
					std::cout << "\t\ttrying: " <<
						     lhs.substr(lookingFor.length()) <<
						     " against '" << s << "'\n";
				if (!lhs.compare(lookingFor.length(), std::string::npos, s)) {
					if (F2C::verbose > 1)
						std::cout << "\t\tMATCH2: " << s << '\n';
					return true;
				}
			}
			return std::any();
		}

		virtual void entry(const std::any &, const std::string &cond,
				   MP::EntryType type, std::string &&word) const override {
			if (type == MP::EntryType::Object) {
				TW.addTargetEntry(s, objPath, cond, std::move(word));
				found = true;
			}
		}

		virtual std::vector<std::string> getVariable(const std::string &id) const override {
			return TW.getVariable(id);
		}

		virtual void enterConditional(std::string &&cond) const override {
			s.emplace_back(std::move(cond));
		}

		virtual void exitConditional() const override {
			s.pop_back();
		}
	private:
		TreeWalker &TW;
		CondStack &s;
		const std::filesystem::path &objPath;
		std::string_view lookingFor;
		bool &found;
	} visitor(*this, s, objPath, lookingFor, found);

	parser.walkAST(archs, visitor, start, objPath.parent_path());

	if (F2C::verbose > 1) {
		std::cout << __func__ << " DONE: obj=" << objPath << " found=" << found << '\n';
	}

	return found;
}

bool TreeWalker::isBuiltIn(const std::string &cond)
{
	// can be empty for unknown vars like ACPI_FUTURE_USAGE
	return cond.empty() || cond == "y" || cond == "m" || cond == "objs";
}

std::optional<std::string> TreeWalker::getCond(const CondStack &s)
{
	for (const auto &e: s | std::views::reverse)
		if (!isBuiltIn(e))
			return e;

	return std::nullopt;
}

std::optional<std::string> TreeWalker::getTristateConf(const CondStack &s)
{
	for (const auto &e: s | std::views::reverse) {
		auto confIt = m_configs.find(e);
		if (confIt == m_configs.end())
			continue;
		if (confIt->second == Kconfig::ConfType::Tristate ||
				confIt->second == Kconfig::ConfType::DefTristate)
			return e;
	}

	return std::nullopt;
}

void TreeWalker::appendToWalk(CondStack s, std::filesystem::path kbPath, std::filesystem::path cwd)
{
	if (m_skipMakefiles.contains(kbPath))
	    return;

	if (!m_visitedMakefiles.emplace(kbPath, s).second) {
		if (F2C::verbose > 1)
			Clr(std::cerr, Clr::YELLOW) << __func__ << ": makefile " << kbPath <<
				" already walked";
		return;
	}
	if (cwd.empty())
		cwd = kbPath.parent_path();
	m_toWalk.emplace(std::move(s), std::move(kbPath), std::move(cwd));
}

constexpr int TreeWalker::getSuppStateWeight(SlKernCVS::SupportState supp)
{
	switch (supp) {
	case SlKernCVS::SupportState::Supported:
		return 10;
	default:
		return static_cast<int>(supp);
	}
}

constexpr bool TreeWalker::moreSupported(SlKernCVS::ConfigValue enabledOld,
					 SlKernCVS::SupportState supportedOld,
					 SlKernCVS::ConfigValue enabledNew,
					 SlKernCVS::SupportState supportedNew)
{
	if (enabledOld != enabledNew)
		return enabledOld < enabledNew;

	return getSuppStateWeight(supportedOld) < getSuppStateWeight(supportedNew);
}

bool TreeWalker::moreSupported(const std::string &cond,
			       const std::filesystem::path &relSrcPath,
			       SlKernCVS::ConfigValue enabled,
			       SlKernCVS::SupportState supported)
{
	auto mapVal = std::make_pair(enabled, supported);
	auto [old, inserted] = m_visitedSources.try_emplace(relSrcPath, mapVal);
	if (inserted)
		return true;

	auto [enabledOld, supportedOld] = old->second;
	if (!moreSupported(enabledOld, supportedOld, enabled, supported)) {
		if (F2C::verbose > 1 &&
		    (enabledOld != enabled || supportedOld != supported))
			Clr() << "ignoring already reported " << relSrcPath <<
				", previously " << static_cast<char>(enabledOld) << '/' <<
				getName(supportedOld) << ", now with " << cond <<
				'/' << static_cast<char>(enabled) << '/' <<
				getName(supported);
		return false;
	}

	old->second = std::move(mapVal);

	return true;
}

/**
 * @brief Find #include "file" in a C source/header and return the paths to those files
 *
 * Only includes with double quotes are considered, and the path is resolved relative to the
 * source file. If the included file does not exist, it is ignored.
 *
 * @param srcPath Path to the C source file
 * @return Vector of paths to the included files
 */
std::vector<std::filesystem::path>
TreeWalker::includesInCSource(const std::filesystem::path &srcPath)
{
	std::ifstream src(srcPath);
	if (!src.is_open()) {
		Clr(std::cerr, Clr::RED) << __func__ << ": cannot open " << srcPath <<
			": " << std::strerror(errno);
		return {};
	}

	std::vector<std::filesystem::path> includes;

	for (std::string line; std::getline(src, line);) {
		std::string_view include(line);
		include = SlHelpers::String::trim(include);

		if (!include.starts_with('#'))
			continue;

		include.remove_prefix(1);
		include = SlHelpers::String::trim(include);

		static const constexpr std::string_view includePrefix = "include";
		if (!include.starts_with(includePrefix))
			continue;

		include.remove_prefix(includePrefix.size());
		include = SlHelpers::String::trim(include);
		if (!include.starts_with('"') || !include.ends_with('"'))
			continue;

		include.remove_prefix(1);
		include.remove_suffix(1);
		auto includePath = srcPath.parent_path() / include;
		if (std::filesystem::exists(includePath))
			includes.emplace_back(std::move(includePath));
	}

	return includes;
}

bool TreeWalker::skipPath(const std::filesystem::path &relPath)
{
	static const std::unordered_set<std::string_view> skipPaths {
		"Documentation",
		"samples",
		"tools",
	};

	const auto first = relPath.begin()->string();
	return skipPaths.contains(first);
}

void TreeWalker::handleCSource(const std::string &cond,
			       std::filesystem::path &&srcPath,
			       SlKernCVS::ConfigValue enabled,
			       const std::optional<std::string> &disabledConfig,
			       const std::filesystem::path &relModule,
			       SlKernCVS::SupportState supported,
			       PathSet &visitedSources)
{
	auto relSrcPath = startRelative(srcPath);
	if (!visitedSources.emplace(relSrcPath).second)
		return;

	if (!relModule.empty())
		m_makeVisitor.moduleFile(relSrcPath, relModule);

	// cond is empty for unconditionally built (obj-y) sources
	if (!cond.empty()) {
		if (m_configs.contains(cond))
			m_makeVisitor.config(relSrcPath, cond);
		else if (F2C::verbose > 0)
			Clr(std::cerr, Clr::YELLOW) << relSrcPath << " depends on \"" << cond <<
						       "\", but that is not defined!";
	}

	if (moreSupported(cond, relSrcPath, enabled, supported))
		m_makeVisitor.fileSupp(relSrcPath, enabled, disabledConfig, supported);

	for (auto &includePath: includesInCSource(srcPath))
		handleCSource(cond, std::move(includePath), enabled, disabledConfig, relModule,
			      supported, visitedSources);
}

std::pair<SlKernCVS::ConfigValue, std::optional<std::string>>
TreeWalker::enabledState(const CondStack &s)
{
	auto enabled = SlKernCVS::ConfigValue::BuiltIn;

	for (const auto &conf: s) {
		if (isBuiltIn(conf))
			continue;

		auto it = m_enabledConfigs.find(conf);
		if (it == m_enabledConfigs.end())
			return {SlKernCVS::ConfigValue::Disabled, conf};

		if (it->second == SlKernCVS::ConfigValue::Module)
			enabled = it->second;
	}

	return {enabled, std::nullopt};
}

/**
 * @brief Handle "obj-X := file.o", see also addRegularEntry()
 *
 * @param s Condition stack
 * @param objPath Object to find sources of
 * @param module Name (path) of the .ko module for \p objPath
 *
 * First, check if this is a simple rule -- one source file per module. If so, it is the short path.
 * If not, tryHandleTarget() needs to find all the sources for the module.
 */
void TreeWalker::handleObject(CondStack &&s, std::filesystem::path &&objPath,
			      std::filesystem::path &&module)
{
	auto relModule = startRelative(module);

	if (F2C::verbose > 1)
		std::cout << "have OBJ: " << objPath << "\n";

	auto relObjPath = startRelative(objPath);
	if (skipPath(relObjPath))
		return;

	// unconditionally built objects (no cond) are still needed in file_support_map: they
	// are built-in and so are the headers they #include
	auto cond = getCond(s).value_or(std::string{});

	auto [enabled, disabledConfig] = enabledState(s);
	auto supported = m_supp.supportState(relModule);

	for (const auto &suffix : { ".c", ".S", ".rs" }) {
		auto srcPath = objPath;
		srcPath.replace_extension(suffix);
		if (std::filesystem::exists(srcPath)) {
			if (auto confOpt = getTristateConf(s))
				m_makeVisitor.module(relModule, *confOpt, supported);
			else
				relModule.clear();

			if (srcPath.extension() == ".c") {
				// #includes can be recursive...
				PathSet visitedSources;
				handleCSource(std::move(cond), std::move(srcPath),
					      enabled, disabledConfig, std::move(relModule),
					      supported, visitedSources);
			}

			return;
		}
	}

	s.emplace_back(std::move(cond));
	if (!tryHandleTarget(std::move(s), objPath) && F2C::verbose)
		std::cerr << objPath << " source not found\n";
}

/// @brief Handle "obj-X := file.o" or "obj-X := dir/", where X is \p cond and file/dir is \p word
void TreeWalker::addRegularEntry(CondStack s, const std::filesystem::path &kbPath,
				 const std::any &interesting,
				 std::string cond,
				 MP::EntryType type,
				 const std::string &word)
{
	if (type == MP::EntryType::Directory) {
		auto absolute = std::any_cast<bool>(interesting);
		auto dir = absolute ? start / word : kbPath.parent_path() / word;
		if (F2C::verbose > 1)
			std::cout << "pushing dir (" << (absolute ? "abs" : "rela") << "): " <<
				     dir << "\n";
		s.emplace_back(std::move(cond));
		addDirectory(kbPath, std::move(s), dir);
	} else if (type == MP::EntryType::Object) {
		s.emplace_back(std::move(cond));
		auto obj = kbPath.parent_path() / word;
		auto module = obj;
		module.replace_extension();
		handleObject(std::move(s), std::move(obj), std::move(module));
	}
}

/// @brief Handle one queued Kbuild file
void TreeWalker::handleKbuildFile(ToWalkEntry &&entry)
{
	if (F2C::verbose > 1)
		std::cout << __func__ << ": " << entry.kbPath << "\n";

	if (!parser.parse(entry.kbPath))
		RunEx("cannot parse ") << entry.kbPath << raise;

	class RegularVisitor : public MP::EntryVisitor {
	public:
		RegularVisitor(TreeWalker &TW, ToWalkEntry &entry)
			: TW(TW), m_entry(entry) {}

		virtual std::any isInteresting(const std::string &lhs) const override {
			 static constexpr const std::pair<std::string_view, bool> lookingFor[] = {
				 { "lib-", false },
				 { "obj-", false },
				 { "subdir-", false },
				 { "platform-", false },
				 { "core-", true },
				 { "drivers-", true },
				 { "libs-", true },
				 { "net-", true },
				 { "virt-", true },
			 };

			 for (const auto &LF: lookingFor)
				 if (lhs.starts_with(LF.first))
					 return LF.second;

			 return std::any();
		}

		virtual void entry(const std::any &interesting, const std::string &cond,
				   MP::EntryType type, std::string &&word) const override {
			TW.addRegularEntry(m_entry.cs, m_entry.kbPath, interesting, cond, type,
					   std::move(word));
		}

		virtual void include(std::filesystem::path &&dest) const override {
			TW.appendToWalk(m_entry.cs, std::move(dest), m_entry.cwd);
		}

		virtual std::vector<std::string> getVariable(const std::string &id) const override {
			return TW.getVariable(id);
		}

		virtual void setVariable(const std::string &id, bool reset,
				      const std::string &val) const override {
			if (reset)
				TW.m_vars.erase(id);
			TW.m_vars.emplace(id, val);
		}

		virtual void enterConditional(std::string &&cond) const override {
			m_entry.cs.emplace_back(std::move(cond));
		}

		virtual void exitConditional() const override {
			m_entry.cs.pop_back();
		}
	private:
		TreeWalker &TW;
		ToWalkEntry &m_entry;
	} visitor(*this, entry);

	parser.walkAST(archs, visitor, start, entry.cwd);
}

/// @brief Find Kbuild or Makefile in @p path and add it to the queue
void TreeWalker::addDirectory(const std::filesystem::path &kbPath, CondStack s,
			      const std::filesystem::path &path)
{
	if (F2C::verbose > 1) {
		std::cout << __func__ << ": path=" << path << " cond=[";
		for (const auto &e: s)
			std::cout << e << ",";
		std::cout << "]\n";
	}

	for (const auto &kb_file: { "Kbuild", "Makefile" }) {
		if (std::filesystem::exists(path / kb_file)) {
			appendToWalk(std::move(s), path / kb_file);
			return;
		}
	}

	if (!F2C::quiet)
		std::cerr << __func__ << ": " << kbPath << ": Kbuild/Makefile not found in " <<
			     path << "\n";
}

/// @brief The top-level function to walk the source tree. The queue is preinitialized in
/// the constructor.
void TreeWalker::walk()
{
	for (; !m_toWalk.empty(); m_toWalk.pop())
		handleKbuildFile(std::move(m_toWalk.front()));
}
