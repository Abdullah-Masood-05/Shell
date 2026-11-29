#pragma once

namespace Nilesoft
{
	struct REGOP
	{
		bool REGISTER;
		bool UNREGISTER;
		bool TREAT;
		bool CONTEXTMENU;
		bool FOLDEREXTENSIONS;
		bool ICONOVERLAY;
		bool RESTART;
		bool SILENT;
		// Per-user registration (HKCU\Software\Classes only, no elevation).
		bool USER;
	};

	// Which registry store a registration is written to.
	//   Machine: HKLM\SOFTWARE\Classes (administrators only, every user).
	//   User:    HKCU\Software\Classes (the current user only, no elevation).
	enum class RegScope { Machine, User };

	class RegistryConfig
	{
#define	APP_SIG						L" @nilesoft.shell"
#define	APP_COMP_NAME				APP_COMPANY L"." APP_NAME
#define APP_KEY						L"SOFTWARE\\" APP_COMPANY L"\\" APP_NAME

//L"SOFTWARE\\Classes\\Drive\\shellex\\FolderExtensions\\"
#define HKLM_DRIVE_FolderExtensions	L"SOFTWARE\\Classes\\Drive\\shellex\\FolderExtensions\\" CLS_FolderExtensions
#define HKCR_CONTEXTMENUHANDLERS	L"\\shellex\\ContextMenuHandlers\\" APP_SIG

#define HKLM_CURRENTVERSION			L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion"
// The same path exists under HKCU; it is used there for per-user registration.
#define HKLM_APPROVED				HKLM_CURRENTVERSION L"\\Shell Extensions\\Approved"
#define HKLM_ICONOVERLAY			HKLM_CURRENTVERSION L"\\Explorer\\ShellIconOverlayIdentifiers\\" APP_SIG

		//Computer\HKEY_LOCAL_MACHINE\SOFTWARE\Classes\CLSID\{86ca1aa0-34aa-4e8b-a509-50c905bae2a2}
		//reg.exe add "HKCU\Software\Classes\CLSID\{86ca1aa0-34aa-4e8b-a509-50c905bae2a2}\InprocServer32" /f /ve
		// The per-user Windows 11 redirect built on that key lives in exe/src/Main.cpp.

		// Registration is written to, and removed from, one store explicitly:
		// HKLM\SOFTWARE\Classes or HKCU\Software\Classes. Never through the
		// merged HKEY_CLASSES_ROOT view: a write or delete through HKCR goes to
		// HKCU\Software\Classes whenever the key already exists there, so with
		// a per-user registration present, a machine register/unregister used to
		// land in (or delete) that user's entries instead of the machine's.
		//   https://learn.microsoft.com/windows/win32/sysinfo/hkey-classes-root-key
		//
		// Reads that decide whether Explorer will find us (IsRegistered(), used
		// by the DLL) still go through HKCR, because that is the view Explorer
		// itself resolves CLSIDs and handlers through.
	public:
		static constexpr REGSAM view = KEY_WOW64_64KEY;
		// The 32-bit view, used only for the context-menu CLSID of shell.x86.dll.
		static constexpr REGSAM view32 = KEY_WOW64_32KEY;

		static HKEY Root(RegScope scope)
		{
			return scope == RegScope::User ? HKEY_CURRENT_USER : HKEY_LOCAL_MACHINE;
		}

		// "Software\Classes\<subkey>", relative to Root().
		static string ClassesKey(const wchar_t *subkey)
		{
			string key = L"Software\\Classes\\";
			key += subkey;
			return key.move();
		}

		static string ClsidKey(const wchar_t *clsid)
		{
			string key = L"CLSID\\";
			key += clsid;
			return ClassesKey(key.c_str()).move();
		}

		static bool KeyExists(HKEY root, const wchar_t *subkey, REGSAM v = view)
		{
			HKEY key{};
			if(ERROR_SUCCESS != ::RegOpenKeyExW(root, subkey, 0, KEY_QUERY_VALUE | v, &key))
				return false;
			::RegCloseKey(key);
			return true;
		}

		// Creates the key if needed and sets one REG_SZ value. Unlike
		// RegistryKey::SetString an empty string is allowed.
		static bool SetString(HKEY root, const wchar_t *subkey, const wchar_t *name, const wchar_t *value, REGSAM v = view)
		{
			HKEY key{};
			if(ERROR_SUCCESS != ::RegCreateKeyExW(root, subkey, 0, nullptr, REG_OPTION_NON_VOLATILE,
												  KEY_SET_VALUE | v, nullptr, &key, nullptr))
				return false;
			auto bytes = static_cast<DWORD>((::wcslen(value) + 1) * sizeof(wchar_t));
			auto rc = ::RegSetValueExW(key, name, 0, REG_SZ, reinterpret_cast<const BYTE *>(value), bytes);
			::RegCloseKey(key);
			return rc == ERROR_SUCCESS;
		}

		// Reads a REG_SZ value; false if the key or value is missing.
		static bool GetString(HKEY root, const wchar_t *subkey, const wchar_t *name, string &value)
		{
			wchar_t buffer[MAX_PATH * 2]{};
			DWORD bytes = sizeof(buffer);
			if(ERROR_SUCCESS != ::RegGetValueW(root, subkey, name, RRF_RT_REG_SZ | RRF_SUBKEY_WOW6464KEY,
											   nullptr, buffer, &bytes))
				return false;
			value = buffer;
			return true;
		}

		// Deletes a key and everything below it, in the same registry view the
		// keys were created in. True if the key existed and is gone.
		static bool DeleteTree(HKEY root, const wchar_t *subkey, REGSAM v = view)
		{
			HKEY key{};
			if(ERROR_SUCCESS != ::RegOpenKeyExW(root, subkey, 0,
												DELETE | KEY_ENUMERATE_SUB_KEYS | KEY_QUERY_VALUE | KEY_SET_VALUE | v,
												&key))
				return false;
			::RegDeleteTreeW(key, nullptr);
			::RegCloseKey(key);
			return ERROR_SUCCESS == ::RegDeleteKeyExW(root, subkey, v, 0);
		}

		static bool DeleteValue(HKEY root, const wchar_t *subkey, const wchar_t *name, REGSAM v = view)
		{
			HKEY key{};
			if(ERROR_SUCCESS != ::RegOpenKeyExW(root, subkey, 0, KEY_SET_VALUE | v, &key))
				return false;
			auto rc = ::RegDeleteValueW(key, name);
			::RegCloseKey(key);
			return rc == ERROR_SUCCESS;
		}

		// Deletes a key only if it has no subkeys and no values left.
		static bool DeleteKeyIfEmpty(HKEY root, const wchar_t *subkey)
		{
			HKEY key{};
			if(ERROR_SUCCESS != ::RegOpenKeyExW(root, subkey, 0, KEY_QUERY_VALUE | view, &key))
				return false;
			DWORD subkeys = 1, values = 1;
			auto rc = ::RegQueryInfoKeyW(key, nullptr, nullptr, nullptr, &subkeys, nullptr, nullptr,
										 &values, nullptr, nullptr, nullptr, nullptr);
			::RegCloseKey(key);
			if(rc != ERROR_SUCCESS || subkeys || values)
				return false;
			return ERROR_SUCCESS == ::RegDeleteKeyExW(root, subkey, view, 0);
		}

		public:
			static const wchar_t *GetKeyPath()
			{/*
#ifndef _WIN64
				//if(Is64BitWindows())
				return L"Software\\Classes\\Wow6432Node";
#endif
*/
				return L"Software\\Classes";
			}

			// Whether Explorer, running as the current user, will find the
			// handler: the merged HKCR view, i.e. either scope.
			static bool IsRegistered()
			{
				return IsContextMenu() || IsIconOverlay() || IsFolderExtensions();
			}

			// Whether a registration exists in one particular store.
			static bool IsRegistered(RegScope scope)
			{
				auto root = Root(scope);
				if(KeyExists(root, ClsidKey(CLS_ContextMenu)))
					return true;
				// The icon overlay is only registered machine-wide, and per-user
				// folder extensions always come with the context menu.
				return scope == RegScope::Machine &&
					(KeyExists(root, ClsidKey(CLS_IconOverlay)) || KeyExists(root, ClsidKey(CLS_FolderExtensions)));
			}

			// "none", "user", "machine" or "both".
			static const wchar_t *RegistrationMode()
			{
				auto machine = IsRegistered(RegScope::Machine);
				auto user = IsRegistered(RegScope::User);
				if(machine && user) return L"both";
				if(machine) return L"machine";
				if(user) return L"user";
				return L"none";
			}

			// The DLL path a scope's context-menu CLSID points at (empty if none).
			static string InprocServerPath(RegScope scope)
			{
				string path;
				GetString(Root(scope), (ClsidKey(CLS_ContextMenu) + L"\\InprocServer32").c_str(), nullptr, path);
				return path.move();
			}

			/*
				Stale registrations.

				Shell registers up to three CLSIDs, all served by shell.dll:
				  {...BAF1} context menu, {...BAF2} icon overlay, and {...BAF3}
				  folder extensions (Drive\shellex\FolderExtensions). Machine and
				  per-user registration both write it: it is what makes Explorer
				  load shell.dll while it starts, before the first right-click.
				Explorer loads the DLL each of them names. When one still names an
				older copy (a manual install in C:\Windows\nilesoft, an earlier
				install folder), Explorer maps two shell.dll files, both hook the
				same menu functions, and no menu appears at all. Register() used to
				rewrite only the roles it was asked for, so a stale {...BAF3} from a
				manual upstream install survived every reinstall.
			*/
			struct Role
			{
				const wchar_t *clsid;
				const wchar_t *name;	// as reported by shell -status
				bool REGOP:: *flag;		// the REGOP switch that registers it
			};

			static constexpr Role Roles[] =
			{
				{ CLS_ContextMenu, L"contextMenu", &REGOP::CONTEXTMENU },
				{ CLS_IconOverlay, L"iconOverlay", &REGOP::ICONOVERLAY },
				{ CLS_FolderExtensions, L"folderExtensions", &REGOP::FOLDEREXTENSIONS },
			};

			// The InprocServer32 of `clsid` below `classes` ("Software\Classes",
			// or its WOW6432Node), REG_SZ or REG_EXPAND_SZ, expanded and unquoted.
			// Empty if there is none. Always read in the 64-bit view
			// (RRF_SUBKEY_WOW6464KEY); WOW6432Node is addressed by name.
			static string ServerPath(HKEY root, const wchar_t *classes, const wchar_t *clsid)
			{
				string subkey = classes;
				subkey += L"\\CLSID\\";
				subkey += clsid;
				subkey += L"\\InprocServer32";

				wchar_t raw[MAX_PATH * 2]{};
				DWORD bytes = sizeof(raw) - sizeof(wchar_t);
				if(ERROR_SUCCESS != ::RegGetValueW(root, subkey, nullptr,
												   RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ | RRF_NOEXPAND | RRF_SUBKEY_WOW6464KEY,
												   nullptr, raw, &bytes))
					return {};

				wchar_t expanded[MAX_PATH * 2]{};
				auto n = ::ExpandEnvironmentStringsW(raw, expanded, static_cast<DWORD>(std::size(expanded)));
				string path = (n > 0 && n <= std::size(expanded)) ? expanded : raw;
				path.trim(L" \t\"");
				return path.move();
			}

			static string ServerPath(RegScope scope, const wchar_t *clsid)
			{
				return ServerPath(Root(scope), L"Software\\Classes", clsid).move();
			}

			// Whether two paths name the same file: compared as text first, then,
			// when both exist, by volume and file index, so 8.3 names, case and
			// links do not make the one install look like two.
			static bool SameFile(const wchar_t *a, const wchar_t *b)
			{
				if(!a || !b || !*a || !*b)
					return false;
				if(::CompareStringOrdinal(a, -1, b, -1, TRUE) == CSTR_EQUAL)
					return true;

				auto identity = [](const wchar_t *path, BY_HANDLE_FILE_INFORMATION &info)
				{
					auto h = ::CreateFileW(path, FILE_READ_ATTRIBUTES,
										   FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
										   nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
					if(h == INVALID_HANDLE_VALUE)
						return false;
					auto ok = ::GetFileInformationByHandle(h, &info) != FALSE;
					::CloseHandle(h);
					return ok;
				};

				BY_HANDLE_FILE_INFORMATION ia{}, ib{};
				return identity(a, ia) && identity(b, ib) &&
					ia.dwVolumeSerialNumber == ib.dwVolumeSerialNumber &&
					ia.nFileIndexHigh == ib.nFileIndexHigh &&
					ia.nFileIndexLow == ib.nFileIndexLow;
			}

			// Deletes one role's CLSID and the entries that make Explorer load it,
			// in one store. Used for a stale role this registration does not
			// rewrite, and by Unregister()/UnregisterUser().
			static int RemoveRole(RegScope scope, const wchar_t *clsid)
			{
				auto root = Root(scope);
				int ret = 0;
				if(::CompareStringOrdinal(clsid, -1, CLS_FolderExtensions, -1, TRUE) == CSTR_EQUAL)
				{
					ret += DeleteTree(root, HKLM_DRIVE_FolderExtensions);
				}
				else if(::CompareStringOrdinal(clsid, -1, CLS_IconOverlay, -1, TRUE) == CSTR_EQUAL)
				{
					// Ours by name; only removed while it still names our CLSID.
					string value;
					if(GetString(root, HKLM_ICONOVERLAY, nullptr, value) && value.equals(CLS_IconOverlay))
						ret += DeleteTree(root, HKLM_ICONOVERLAY);
				}
				else
				{
					ret += DeleteValue(root, HKLM_APPROVED, CLS_ContextMenu);
					ret += RegisterContextMenuHandler(scope, false);
				}
				ret += DeleteTree(root, ClsidKey(clsid));
				return ret;
			}

			/*
				Called by Register() and RegisterUser() before they write. For each
				of our CLSIDs in `scope` whose InprocServer32 names a DLL other than
				`dllPath`: a role this registration writes is simply overwritten
				(logged as repointed); any other is removed with its
				FolderExtensions / overlay entry. Every repair is logged. Returns the
				number of repairs.
			*/
			static int RepairStale(RegScope scope, const wchar_t *dllPath, const REGOP &reg)
			{
				int repaired = 0;
				for(const auto &role : Roles)
				{
					auto current = ServerPath(scope, role.clsid).move();
					if(current.empty() || SameFile(current, dllPath))
						continue;

					if(reg.*role.flag)
					{
						Logger::Info(L"Registration repair (%s): %s %s pointed at '%s'; repointing it to '%s'.",
									 scope == RegScope::Machine ? L"machine" : L"user",
									 role.name, role.clsid, current.c_str(), dllPath);
					}
					else
					{
						RemoveRole(scope, role.clsid);
						Logger::Warning(L"Registration repair (%s): removed stale %s %s, which pointed at '%s' "
										L"instead of '%s'. Restart Explorer to unload the old DLL.",
										scope == RegScope::Machine ? L"machine" : L"user",
										role.name, role.clsid, current.c_str(), dllPath);
					}
					repaired++;
				}
				return repaired;
			}

			static bool IsHKCR(const string &key)
			{
				return Registry::Exists(HKCR, L"CLSID\\" + key);
			}

			static bool IsContextMenu()
			{
				return IsHKCR(CLS_ContextMenu);
			}

			static bool IsIconOverlay()
			{
				return IsHKCR(CLS_IconOverlay);
			}

			static bool IsFolderExtensions()
			{
				return IsHKCR(CLS_FolderExtensions);
			}

			// register COM-object: add Software\Classes\CLSID\{<CLSID>} in the scope's store.
			static bool RegisterInprocServer(RegScope scope, const wchar_t *module, const wchar_t *clsid, const wchar_t *value, REGSAM v = view)
			{
				auto root = Root(scope);
				auto key = ClsidKey(clsid).move();
				auto inproc = (key + L"\\InprocServer32").move();

				if(SetString(root, key, nullptr, value, v) &&
				   SetString(root, inproc, nullptr, module, v) &&
				   SetString(root, inproc, L"ThreadingModel", L"Apartment", v))
					return true;

				DeleteTree(root, key, v);
				return false;
			}

			/*
				The 32-bit copy, shell.x86.dll.

				32-bit programs on 64-bit Windows (an Open/Save dialog in a 32-bit
				app) look the CLSID up in the 32-bit registry view and cannot load
				the 64-bit shell.dll. The x64 install therefore ships shell.x86.dll
				next to shell.dll, and only the context-menu CLSID is registered for
				it, in the 32-bit view (...\Classes\WOW6432Node\CLSID). The
				shellex\ContextMenuHandlers keys are shared between the views and
				already exist. Nothing here happens unless that file exists, and
				never in a 32-bit shell.exe.
			*/
			static constexpr auto Dll32Name = L"shell.x86.dll";

			// <folder of dllPath>\shell.x86.dll if that file exists, else empty.
			static string Dll32Path([[maybe_unused]] const wchar_t *dllPath)
			{
				string path;
#ifdef _WIN64
				wchar_t buffer[MAX_PATH * 2]{};
				if(::wcslen(dllPath) < MAX_PATH)
				{
					::wcscpy_s(buffer, dllPath);
					if(auto slash = ::wcsrchr(buffer, L'\\'); slash)
					{
						slash[1] = 0;
						path = buffer;
						path += Dll32Name;
						if(::GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES)
							path.clear();
					}
				}
#endif
				return path.move();
			}

			// The 32-bit view's InprocServer32 of the context menu (empty if none).
			static string InprocServerPath32(RegScope scope)
			{
				return ServerPath(Root(scope), L"Software\\Classes\\WOW6432Node", CLS_ContextMenu).move();
			}

			static void Register32(RegScope scope, const wchar_t *dllPath)
			{
				auto dll32 = Dll32Path(dllPath).move();
				if(dll32.empty())
					return;

				auto root = Root(scope);
				if(!RegisterInprocServer(scope, dll32, CLS_ContextMenu, APP_COMP_NAME, view32))
				{
					Logger::Warning(L"Could not register the 32-bit copy '%s'; 32-bit programs keep Windows' menu.",
									dll32.c_str());
					return;
				}
				// Only consulted when the EnforceShellExtensionSecurity policy is
				// set; harmless otherwise. Written to this view too in case the
				// key is redirected.
				SetString(root, HKLM_APPROVED, CLS_ContextMenu, APP_SIG, view32);
			}

			// Removes the 32-bit view's CLSID, only while it names a shell.x86.dll.
			static void Unregister32([[maybe_unused]] RegScope scope)
			{
#ifdef _WIN64
				auto root = Root(scope);
				auto server = InprocServerPath32(scope).move();
				if(server.empty())
					return;
				auto name = ::wcsrchr(server.c_str(), L'\\');
				if(::CompareStringOrdinal(name ? name + 1 : server.c_str(), -1, Dll32Name, -1, TRUE) != CSTR_EQUAL)
					return;
				DeleteValue(root, HKLM_APPROVED, CLS_ContextMenu, view32);
				DeleteTree(root, ClsidKey(CLS_ContextMenu), view32);
#endif
			}

			// Require admininstrator's rights!
			static bool Register(const wchar_t *dllPath, REGOP reg)
			{
				if(!dllPath || !dllPath[0])
					return false;

				if(!::IsWindows7OrGreater())
					return false;

				constexpr auto scope = RegScope::Machine;
				int ret = 0;

				// Before writing: roles registered to another copy of shell.dll
				// are repointed (by the writes below) or removed.
				RepairStale(scope, dllPath, reg);

				if(reg.FOLDEREXTENSIONS)
				{
					if(RegisterInprocServer(scope, dllPath, CLS_FolderExtensions, APP_COMP_NAME))
					{
						ret++;
						auto key = Registry::LocalMachine.CreateSubKey(HKLM_DRIVE_FolderExtensions, false);
						if(key)
						{
							ret += key.SetString(nullptr, APP_COMP_NAME);
							ret += key.SetInt(L"DriveMask", 0xff);
							key.Close();
						}
						else
						{
							DeleteTree(HKEY_LOCAL_MACHINE, ClsidKey(CLS_FolderExtensions));
							ret = 0;
						}
					}
				}

				if(reg.ICONOVERLAY)
				{
					// register COM-object for overlay icon handler
					if(RegisterInprocServer(scope, dllPath, CLS_IconOverlay, APP_COMP_NAME))
					{
						// register overlay icon handler
						ret += Registry::LocalMachine.SetString(HKLM_ICONOVERLAY, nullptr, CLS_IconOverlay, false);
					}
				}

				if(reg.CONTEXTMENU)
				{
					// register COM-object for shortcut menu handler
					if(RegisterInprocServer(scope, dllPath, CLS_ContextMenu, APP_COMP_NAME))
					{
						if(Registry::LocalMachine.SetString(HKLM_APPROVED, CLS_ContextMenu, APP_SIG, false))
						{
							//register shortcut menu handler
							ret += RegisterContextMenuHandler(scope, true);
							Register32(scope, dllPath);
						}
					}
				}

				if(ret > 0)
				{
					RegisterNss(scope);
					return true;
				}
				return false;
			}

			// Per-user registration. Writes only below HKEY_CURRENT_USER, so it
			// needs no elevation. Covers the context-menu handler for the same
			// classes as machine mode, the folder extensions entry (so Explorer
			// loads shell.dll at start, best effort) and the .nss association;
			// the icon overlay lives in HKLM and is skipped.
			static bool RegisterUser(const wchar_t *dllPath)
			{
				if(!dllPath || !dllPath[0])
					return false;

				if(!::IsWindows7OrGreater())
					return false;

				constexpr auto scope = RegScope::User;

				// The context menu and folder extensions are registered per user;
				// an icon overlay CLSID in HKCU naming another DLL is removed.
				REGOP user{};
				user.CONTEXTMENU = true;
				user.FOLDEREXTENSIONS = true;
				RepairStale(scope, dllPath, user);

				if(!RegisterInprocServer(scope, dllPath, CLS_ContextMenu, APP_COMP_NAME))
					return false;

				if(!RegisterContextMenuHandler(scope, true))
				{
					UnregisterUser();
					return false;
				}

				// Only consulted when the EnforceShellExtensionSecurity policy is
				// set; harmless otherwise. Best effort.
				SetString(HKEY_CURRENT_USER, HKLM_APPROVED, CLS_ContextMenu, APP_SIG);

				Register32(scope, dllPath);

				// Makes Explorer load shell.dll while it starts, so the taskbar
				// hook and settings.preload run before the first right-click.
				// Best effort: the menu works without it.
				if(RegisterInprocServer(scope, dllPath, CLS_FolderExtensions, APP_COMP_NAME))
				{
					auto ok = SetString(HKEY_CURRENT_USER, HKLM_DRIVE_FolderExtensions, nullptr, APP_COMP_NAME);
					if(ok)
					{
						HKEY key{};
						ok = ERROR_SUCCESS == ::RegCreateKeyExW(HKEY_CURRENT_USER, HKLM_DRIVE_FolderExtensions, 0, nullptr,
																REG_OPTION_NON_VOLATILE, KEY_SET_VALUE | view,
																nullptr, &key, nullptr);
						if(ok)
						{
							DWORD mask = 0xff;
							ok = ERROR_SUCCESS == ::RegSetValueExW(key, L"DriveMask", 0, REG_DWORD,
																   reinterpret_cast<const BYTE *>(&mask), sizeof(mask));
							::RegCloseKey(key);
						}
					}
					if(!ok)
						RemoveRole(scope, CLS_FolderExtensions);
				}

				RegisterNss(scope);
				return true;
			}

			// Require administrator's rights!
			static bool Unregister()
			{
				constexpr auto scope = RegScope::Machine;
				auto root = Root(scope);
				int ret = 0;

				// All three CLSIDs and the entries that load them go, whichever of
				// them this build registered and whichever DLL they name: a
				// FolderExtensions entry left behind keeps an old shell.dll
				// loading into Explorer.
				ret += DeleteTree(root, ClsidKey(CLS_FolderExtensions));
				ret += DeleteTree(root, HKLM_DRIVE_FolderExtensions);

				ret += Registry::DeleteSubKey(HKLM, HKLM_ICONOVERLAY);
				// unregister COM-object Delete the CLSID\{<CLSID>} key.
				ret += DeleteTree(root, ClsidKey(CLS_IconOverlay));

				ret += Registry::DeleteKeyValue(HKLM, HKLM_APPROVED, CLS_ContextMenu);
				// unregister COM-object Delete the CLSID\{<CLSID>} key.
				ret += DeleteTree(root, ClsidKey(CLS_ContextMenu));
				ret += RegisterContextMenuHandler(scope, false);
				Unregister32(scope);

				/*if(Windows::Version::Instance().IsWindows11OrGreater())
				{
					string key_treatas;
					key_treatas.format(L"CLSID\\%s\\TreatAs", string::ToString(IID_FileExplorerContextMenu, 2).c_str());
					Registry::DeleteSubKey(HKCR, key_treatas);
				}
				*/
				UnregisterNss(scope);

				return ret > 0;// == 5;
			}

			// Removes everything RegisterUser() wrote. Never touches HKLM.
			static bool UnregisterUser()
			{
				constexpr auto scope = RegScope::User;
				int ret = 0;
				ret += DeleteValue(HKEY_CURRENT_USER, HKLM_APPROVED, CLS_ContextMenu);
				ret += DeleteTree(Root(scope), ClsidKey(CLS_ContextMenu));
				ret += RegisterContextMenuHandler(scope, false);
				Unregister32(scope);
				// The folder extensions role is written per user (RegisterUser);
				// the icon overlay never is, but an HKCU copy of it would shadow
				// the machine one for this user.
				RemoveRole(scope, CLS_IconOverlay);
				RemoveRole(scope, CLS_FolderExtensions);
				UnregisterNss(scope);
				return ret > 0;
			}

			// NOTE: The function add or removes the {{<CLSID>}} key under
			// Software\Classes\<type>\shellex\ContextMenuHandlers in the scope's store.
			static bool RegisterContextMenuHandler(RegScope scope, const wchar_t *fileType, bool bRegister)
			{
				if(!fileType || !fileType[0])
					return false;

				wchar_t default_value[MAX_PATH] { 0 };
				if(*fileType == L'.')
				{
					// Resolved through the merged view: the ProgID Explorer will
					// actually use for the extension.
					auto key = Registry::ClassesRoot.OpenSubKey(fileType);
					// If the key exists and its default value is not empty,
					// use the ProgID as the file type.
					if(key)
					{
						if(key.GetString(nullptr, default_value, MAX_PATH))
							fileType = default_value;
						key.Close();
					}
				}

				string subKey = fileType;
				subKey += HKCR_CONTEXTMENUHANDLERS;
				subKey = ClassesKey(subKey.c_str()).move();
				// key Software\Classes\<Types>\shellex\ContextMenuHandlers\{{<CLSID>}}
				// Create
				if(bRegister)
					return SetString(Root(scope), subKey, nullptr, CLS_ContextMenu);
				// Remove
				return DeleteTree(Root(scope), subKey);
			}

			// Update Registry
			// true	 = Register the context menu handler.
			// false = Unregister the context menu handler.
			static bool RegisterContextMenuHandler(RegScope scope, bool _register)
			{
				int res = 0;
				// The context menu handler is associated with the classes.
				res += RegisterContextMenuHandler(scope, L"*", _register);
				res += RegisterContextMenuHandler(scope, L"Directory", _register);
				//res += RegisterContextMenuHandler(scope, L"AllFileSystemObjects", _register);
				res += RegisterContextMenuHandler(scope, L"Drive", _register);
				res += RegisterContextMenuHandler(scope, L"Folder", _register);
				res += RegisterContextMenuHandler(scope, L"Directory\\Background", _register);
				res += RegisterContextMenuHandler(scope, L"DesktopBackground", _register);
				res += RegisterContextMenuHandler(scope, L"LibraryFolder", _register);
				res += RegisterContextMenuHandler(scope, L"LibraryFolder\\Background", _register);
				return res > 0;
			}

			static constexpr auto NssOpenCommand = L"notepad \"%1\"";

			// .nss: plain text, opened with Notepad.
			static void RegisterNss(RegScope scope)
			{
				auto root = Root(scope);
				auto nss = ClassesKey(L".nss").move();
				SetString(root, nss, L"Content Type", L"text/plain");
				SetString(root, (nss + L"\\shell\\open\\command").c_str(), nullptr, NssOpenCommand);
			}

			static void UnregisterNss(RegScope scope)
			{
				auto root = Root(scope);
				auto nss = ClassesKey(L".nss").move();

				if(scope == RegScope::Machine)
				{
					DeleteTree(root, nss);
					return;
				}

				// HKCU\Software\Classes\.nss may also hold the user's own choices
				// (OpenWithProgids, an editor's ProgID), so only what RegisterNss
				// wrote is removed, and keys only once nothing else is left.
				auto open = (nss + L"\\shell\\open").move();
				auto command = (open + L"\\command").move();
				string value;
				if(GetString(root, command, nullptr, value) && value.equals(NssOpenCommand))
				{
					DeleteValue(root, command, nullptr);
					DeleteKeyIfEmpty(root, command);
				}
				DeleteKeyIfEmpty(root, open);
				DeleteKeyIfEmpty(root, (nss + L"\\shell").c_str());

				if(GetString(root, nss, L"Content Type", value) && value.equals(L"text/plain"))
					DeleteValue(root, nss, L"Content Type");
				DeleteKeyIfEmpty(root, nss);
			}

			static bool get(const wchar_t* subkey, const wchar_t *name, string &value)
			{
				string _subkey = APP_KEY;
				if(subkey)
				{
					if(subkey[0] != L'\\')
						_subkey += L"\\";
					_subkey += subkey;
				}

				if(auto key = Registry::CurrentUser.OpenSubKey(_subkey, true, false); key)
					return key.ReadString(name, value);
				return false;
			}

			static bool get(const wchar_t *subkey, const wchar_t *name, int &value)
			{
				string _subkey = APP_KEY;
				if(subkey)
				{
					if(subkey[0] != L'\\')
						_subkey += L"\\";
					_subkey += subkey;
				}

				if(auto key = Registry::CurrentUser.OpenSubKey(_subkey, true, false); key)
				{
					value = key.GetInt(name, value);
					return true;
				}
				return false;
			}
		};
	}
