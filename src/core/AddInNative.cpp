#include "pch.h"

#include "../version.h"
#define STRINGIZE2(s) #s
#define STRINGIZE(s) STRINGIZE2(s)

#ifdef _WINDOWS
#pragma warning (disable : 4267)
#else
#include <unistd.h>
#include <stdlib.h>
#include <signal.h>
#endif

#include <wchar.h>
#include <chrono>
#include <sstream>

#include "AddInNative.h"
#include "../helpers/ServiceTools.h"
#include "../platform/HidingRules.h"
#include "../platform/Journal.h"

#ifdef _WINDOWS

HMODULE hModule = nullptr;

BOOL APIENTRY DllMain(HMODULE module, DWORD  ul_reason_for_call, LPVOID lpReserved)
{
	switch (ul_reason_for_call)
	{
	case DLL_PROCESS_ATTACH:
		::DisableThreadLibraryCalls(module);
		::hModule = module;
		break;
	case DLL_THREAD_ATTACH:
	case DLL_THREAD_DETACH:
	case DLL_PROCESS_DETACH:
		break;
	}
	return TRUE;
}
#endif

const WCHAR_T* GetClassNames()
{
	// Статичний буфер: платформа читає рядок одразу після повернення з виклику,
	// тож він мусить пережити цей стековий фрейм.
	static const std::u16string names = AddInNative::getComponentNames();
	return reinterpret_cast<const WCHAR_T*>(names.c_str());
}

long GetClassObject(const WCHAR_T* wsName, IComponentBase** pInterface)
{
	// pInterface — обов'язковий OUT-параметр контракту; ненульовий *pInterface
	// означає, що виклик уже когось туди поклав, і ми його не перетираємо.
	if (!pInterface || *pInterface) return 0;
	const auto className = std::u16string(reinterpret_cast<const char16_t*>(wsName));
	*pInterface = AddInNative::CreateObject(className);
	// Контракт 1С: ненульове значення = успіх. Саме 1, а не адреса — приведення
	// 64-бітного вказівника до long усікає його (UB на x64).
	return *pInterface ? 1 : 0;
}

long DestroyObject(IComponentBase** pInterface)
{
	if (!pInterface || !*pInterface) return -1;
	delete *pInterface;
	*pInterface = nullptr;
	return 0;
}

std::map<std::u16string, CompFunction>& AddInNative::components() {
	static std::map<std::u16string, CompFunction> registry;
	return registry;
}

// Номер - до тіла: конструктори похідних класів уже логують.
AddInNative::AddInNative(void) : result(nullptr, this), journalId_(Journal::NewObject()) {
	AddProperty(u"Version", u"Версия", [&](VH var) { var = this->version(); });
	// Общий для всех компонент включатель логирования (делегат в ServiceTools).
	AddFunction(u"EnableLogging", u"ИспользоватьЛогирование",
		Ret([this](VH logLevel, VH logFilePath) {
			try {
				std::string level = logLevel;
				std::string path = logFilePath;
				return ServiceTools::EnableComponentLogging(this, level, path);
			}
			catch (...) { return false; }
		}),
		// Явный тип: из-за перегрузки с vector<ParamSpec>
		// braced-list без типа неоднозначен
		MethDefaults{ {0, DefaultHelper(u"info")}, {1, DefaultHelper(u"")} });
	coreMethods_ = static_cast<long>(meths_.size());
}

// Єдине місце, де об'єкт зникає з журналу; разом з останнім об'єктом журнал закриває файл.
AddInNative::~AddInNative()
{
	Journal::ObjectDone(journalId_);
}

std::string AddInNative::version()
{
	return STRINGIZE(VERSION_FULL);
}

bool AddInNative::Init(void* pConnection)
{
	// pConnection — міст назад у 1С (IAddInDefBase); без нього AddError/
	// PostExternalEvent не мають кому доставляти повідомлення.
	std::lock_guard<std::mutex> lock(connectMutex_);
	m_iConnect = static_cast<IAddInDefBase*>(pConnection);
	if (!m_iConnect) return false;
	m_iConnect->SetEventBufferDepth(100);
	return true;
}

bool AddInNative::setMemManager(void* memory)
{
	// Повертаємо саме результат присвоєння: успіх ініціалізації = менеджер не nullptr.
	return m_iMemory = static_cast<IMemoryManager*>(memory);
}

long AddInNative::GetInfo()
{
	// Версія компонентної технології, якої вимагає платформа 1С від зовнішньої компоненти.
	return 2000;
}

void AddInNative::Done()
{
	// З цього моменту зв'язок з 1С недійсний: під тим самим м'ютексом, що й
	// AddError/PostExternalEvent, обнуляємо m_iConnect, щоб фонові потоки
	// транспортів припинили постити події в уже завершений хост.
	std::lock_guard<std::mutex> lock(connectMutex_);
	m_iConnect = nullptr;
}

// ============================ події журналу ============================

// Журнал лише дивиться: 1С дістає те саме, що й без нього. Усе, що тут може кинути, стоїть під власним перехопленням:
// за збою подія йде без значень. Параметри читаються прямо з tVariant: TypeError адаптера реєстрував би помилку для 1С.
namespace {

using Hiding::Json;
using Hiding::Place;

std::atomic<uint64_t> lastCall{ 0 };
std::atomic<uint64_t> snapshots{ 0 };

std::string Utf8(const std::u16string& text)
{
	return AddInNative::WCHAR2MB(std::basic_string_view<WCHAR_T>(reinterpret_cast<const WCHAR_T*>(text.data()), text.size()));
}

/// Ті типи, які читає VariantHelper, і з тих самих полів. Інший тип - null; журнал назве його номер.
bool IsReadable(TYPEVAR vt)
{
	switch (vt) {
	case VTYPE_EMPTY: case VTYPE_NULL:
	case VTYPE_I2: case VTYPE_I4: case VTYPE_UI1: case VTYPE_ERROR:
	case VTYPE_R4: case VTYPE_R8: case VTYPE_BOOL: case VTYPE_PWSTR: case VTYPE_BLOB:
		return true;
	default:
		return false;
	}
}

Json ReadVariant(const tVariant& v)
{
	switch (v.vt) {
	case VTYPE_I2: case VTYPE_I4: case VTYPE_UI1: case VTYPE_ERROR:
		return v.lVal;
	case VTYPE_R4:   return v.fltVal;
	case VTYPE_R8:   return v.dblVal;
	case VTYPE_BOOL: return v.bVal;
	case VTYPE_PWSTR:   // до нуля, а не wstrLen - як Get<std::u16string>
		return v.pwstrVal ? AddInNative::WCHAR2MB(v.pwstrVal) : std::string();
	case VTYPE_BLOB:
		return Json::binary(v.pstrVal ? std::vector<uint8_t>(v.pstrVal, v.pstrVal + v.strLen) : std::vector<uint8_t>());
	default:
		return nullptr;
	}
}

Json UnreadableMark(TYPEVAR vt) { return { { "~", "vt" }, { "vt", vt } }; }

/// Назва події чи код помилки: видно, лише коли це ідентифікатор.
Json HideName(const std::string& name)
{
	static const Hiding::Table table{ {}, {
		{ "name", Place::Frame, "", Hiding::Rule::Pattern("[A-Za-z][A-Za-z_]{0,39}[0-9]{0,2}") } } };
	return Hiding::Hide(table, "name", Place::Frame, name);
}

} // namespace

/// Живе на стеку Dispatch: конструктор пише call, деструктор - ret, тож ret є на кожному виході.
class AddInNative::CallRecord
{
public:
	CallRecord(const AddInNative& object, long index, const tVariant* retValue, const tVariant* params, long count) noexcept
		: object_(object), method_(object.meths_[index]), isCore_(index < object.coreMethods_),
		  retValue_(retValue), params_(params), count_(params ? count : 0), previous_(current_)
	{
		current_ = this;
		if (!Journal::Enabled(Journal::Level::Error)) return;   // журналу немає
		number_ = ++lastCall;
		Prepare();
		if (Journal::Enabled(Journal::Level::Info)) {
			Json fields;
			if (ready_) Put(fields, "args", [&] { return Hidden(Place::Args, before_); });
			Write("call", Journal::Level::Info, std::move(fields));
		}
		start_ = std::chrono::steady_clock::now();
	}

	~CallRecord()
	{
		current_ = previous_;
		if (!Journal::Enabled(Journal::Level::Error)) return;
		const Journal::Level level = ok_ && !error_ ? Journal::Level::Info : Journal::Level::Error;
		if (!Journal::Enabled(level)) return;
		const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start_).count();

		const bool openedInside = number_ == 0;
		if (openedInside) {
			number_ = ++lastCall;
			Prepare();
		}
		Json fields;
		if (!openedInside) Put(fields, "ms", [&] { return Json(ms); });
		Put(fields, "ok", [&] { return Json(ok_); });
		if (ready_) {
			if (openedInside) Put(fields, "args", [&] { return Hidden(Place::Args, before_); });
			if (ok_ && retValue_) Put(fields, "result", [&] { return Result(); });
			if (!openedInside) PutOut(fields);
		}
		if (error_) Put(fields, "error", [&] { return Error(); });
		Write("ret", level, std::move(fields));
	}

	CallRecord(const CallRecord&) = delete;
	CallRecord& operator=(const CallRecord&) = delete;

	bool Done(bool ok) noexcept { return ok_ = ok; }

	/// Найближчий виклик цього об'єкта на цьому потоці; немає - nullptr.
	static CallRecord* Of(const AddInNative* object) noexcept
	{
		CallRecord* call = current_;
		while (call && &call->object_ != object) call = call->previous_;
		return call;
	}

	void SetError(bool byFacade, Json code, std::string text, bool foreign) noexcept
	{
		if (!byFacade && error_ && error_->byFacade) return;
		error_.emplace(CallError{ byFacade, std::move(code), std::move(text), foreign });
	}
	void ClearError() noexcept { error_.reset(); }

private:
	struct CallError {
		bool byFacade;
		Json code;
		std::string text;   // з позначками Foreign
		bool foreign;
	};
	struct Snapshot {
		Json values;                    // об'єкт створює Take: без журналу пам'ять не виділяється
		std::vector<TYPEVAR> types;
	};

	/// Таблиця, знімок і ключ методу. Не вдалось - події без значень.
	void Prepare() noexcept
	{
		try {
			const Hiding::Table& core = object_.AddInNative::JournalRules();
			const Hiding::Table& own = object_.JournalRules();
			hasOwnRules_ = &own != &core;
			rules_ = isCore_ ? &core : &own;
			before_ = Take();
			key_ = Hiding::MethodKey(*rules_, Utf8(method_.nameEn), before_.values);
			ready_ = true;
		}
		catch (...) {}
	}

	Snapshot Take() const
	{
		++snapshots;
		Snapshot out{ Json::object(), {} };
		for (long i = 0; i < count_; ++i) {
			const size_t at = static_cast<size_t>(i);
			const bool named = at < method_.params.size() && !method_.params[at].nameEn.empty();
			out.values[named ? Utf8(method_.params[at].nameEn) : std::to_string(i)] = ReadVariant(params_[i]);
			out.types.push_back(params_[i].vt);
		}
		return out;
	}

	Json Hidden(Place place, const Snapshot& snapshot) const
	{
		Json out = Hiding::Hide(*rules_, key_, place, snapshot.values);
		size_t i = 0;
		for (const auto& item : snapshot.values.items()) {
			const TYPEVAR vt = snapshot.types[i++];
			if (!IsReadable(vt)) out[item.key()] = UnreadableMark(vt);
		}
		return out;
	}

	Json Result() const
	{
		if (!IsReadable(retValue_->vt)) return UnreadableMark(retValue_->vt);
		return Hiding::Hide(*rules_, key_, Place::Result, ReadVariant(*retValue_));
	}

	/// Параметри, які обробник змінив: порівнюються сирі значення, приховується вже різниця.
	void PutOut(Json& fields) const noexcept
	{
		try {
			const Snapshot after = Take();
			Snapshot changed{ Json::object(), {} };
			size_t i = 0;
			for (const auto& item : after.values.items()) {
				const TYPEVAR vt = after.types[i];
				if (vt != before_.types[i++] || item.value() != before_.values.at(item.key())) {
					changed.values[item.key()] = item.value();
					changed.types.push_back(vt);
				}
			}
			if (!changed.types.empty()) Put(fields, "out", [&] { return Hidden(Place::Out, changed); });
		}
		catch (...) {}
	}

	Json Error() const
	{
		constexpr size_t kMaxText = 1000;
		const ServiceTools::ForeignSplit text = ServiceTools::SplitForeign(error_->text);
		std::string shown;
		if (hasOwnRules_ && !error_->foreign && error_->code != "EXCEPTION")
			shown = Hiding::CleanDeviceText(text.journal, kMaxText);
		return {
			{ "code", error_->code.is_string() ? HideName(error_->code.get<std::string>()) : error_->code },
			{ "text", shown.empty() ? Hiding::Marker(text.clean) : Json(shown) },
		};
	}

	template <typename Build>
	void Put(Json& fields, const char* name, Build build) const noexcept
	{
		try {
			Json value = build();
			fields[name] = std::move(value);
		}
		catch (...) {}
	}

	void Write(const char* ev, Journal::Level level, Json values) const noexcept
	{
		try {
			Json fields = { { "n", number_ }, { "cls", Utf8(object_.name) }, { "m", Utf8(method_.nameEn) } };
			if (values.is_object()) fields.update(values);
			Journal::Write({ level, ev, object_.journalId_, std::move(fields) });
		}
		catch (...) {}
	}

	static thread_local CallRecord* current_;

	const AddInNative& object_;
	const MethDesc& method_;
	const bool isCore_;
	const tVariant* const retValue_;
	const tVariant* const params_;
	const long count_;
	CallRecord* const previous_;

	uint64_t number_ = 0;                       // 0 - до обробника журналу не було
	std::chrono::steady_clock::time_point start_;
	bool ready_ = false;                        // таблиця, знімок і ключ є
	bool hasOwnRules_ = false;
	const Hiding::Table* rules_ = nullptr;
	Snapshot before_;
	std::string key_;                           // з аргументів до обробника; той самий для args, result і out
	bool ok_ = false;
	std::optional<CallError> error_;
};

thread_local AddInNative::CallRecord* AddInNative::CallRecord::current_ = nullptr;

const Hiding::Table& AddInNative::JournalRules() const
{
	static const Hiding::Table table{ {}, {
		{ "EnableLogging", Place::Args, "0", Hiding::Rule::Words({
			"off", "error", "warn", "info", "debug", "trace", "Off", "Error", "Warn", "Info", "Debug", "Trace",
			"0", "1", "2", "3", "4", "5" }) },
		{ "EnableLogging", Place::Args, "1", Hiding::Rule::Path() },
		{ "EnableLogging", Place::Result, "", Hiding::Rule::Flag() } } };
	return table;
}

void AddInNative::CallErrorSet(const std::string& code, const std::string& text, bool foreign) noexcept
{
	CallRecord* const call = CallRecord::Of(this);
	if (!call || !Journal::Enabled(Journal::Level::Error)) return;
	try { call->SetError(true, code, text, foreign); }
	catch (...) {}
}

void AddInNative::CallErrorCleared() noexcept
{
	if (CallRecord* const call = CallRecord::Of(this)) call->ClearError();
}

uint64_t AddInNative::JournalSnapshots() { return snapshots; }

bool AddInNative::PostExternalEvent(const std::u16string& message, const std::u16string& data)
{
	// ExternalEvent приймає WCHAR_T* без const — віддаємо mutable-буфери
	// локальних копій (u16string::data() не-const з C++17); платформа копіює
	// їх синхронно всередині виклику
	std::u16string src = name, msg = message, dat = data;
	bool delivered = false;
	{
		std::lock_guard<std::mutex> lock(connectMutex_);
		if (!m_iConnect) return false;
		delivered = m_iConnect->ExternalEvent(
			reinterpret_cast<WCHAR_T*>(src.data()),
			reinterpret_cast<WCHAR_T*>(msg.data()),
			reinterpret_cast<WCHAR_T*>(dat.data()));
	}
	// Поза м'ютексом: диск не сміє тримати тих, хто чекає на зв'язок з 1С.
	if (Journal::Enabled(Journal::Level::Info)) {
		try {
			Journal::Write({ Journal::Level::Info, "event", journalId_,
				{ { "name", HideName(Utf8(message)) }, { "data", Hiding::Marker(Utf8(data)) } } });
		}
		catch (...) {}
	}
	return delivered;
}

bool AddInNative::RegisterExtensionAs(WCHAR_T** wsLanguageExt)
{
	// Платформа знає розширення мови під іменем компоненти; W() при відмові
	// виділення пам'яті кидає bad_alloc, тож порожній результат сюди не долітає.
	*wsLanguageExt = W(name.c_str());
	return *wsLanguageExt != nullptr;
}

// Нормалізація для індексу імен. Латиниця — через ASCII-зсув; кирилиця —
// через таблицю діапазонів UTF-16, бо std::towupper залежить від локалі,
// а компонента мусить поводитись однаково незалежно від налаштувань машини.
std::u16string AddInNative::NormalizeName(std::u16string_view name) {
	std::u16string out;
	out.reserve(name.size());
	for (char16_t c : name) {
		if (c >= u'a' && c <= u'z')                 c = char16_t(c - u'a' + u'A');
		else if (c >= 0x0430 && c <= 0x044F)        c = char16_t(c - 0x20);   // а-я -> А-Я
		else if (c == 0x0451)                       c = 0x0401;               // ё -> Ё
		// ґ/Ґ (U+0491/U+0490) лежать ПОЗА цим діапазоном і свідомо НЕ згортаються:
		// жодне зареєстроване ім'я в src/components та src/drivers їх не містить.
		else if (c >= 0x0450 && c <= 0x045F)        c = char16_t(c - 0x50);   // ѐ-џ -> Ѐ-Џ (і, ї, є)
		out.push_back(c);
	}
	return out;
}

long AddInNative::GetNProps()
{
	return static_cast<long>(props_.size());
}

long AddInNative::FindProp(const WCHAR_T* wsPropName)
{
	if (!wsPropName) return -1;
	const auto it = propIndex_.find(NormalizeName(
		std::u16string(reinterpret_cast<const char16_t*>(wsPropName))));
	return (it == propIndex_.end()) ? -1 : it->second;
}

// Пам'ять під рядок виділяє МЕНЕДЖЕР 1С — інакше платформа не зможе її звільнити.
// Аліас: 0 -> англійське ім'я, 1 -> національне (за порожнього — англійське),
// будь-що інше -> nullptr. Платформа за межі 0..1 не ходить.
const WCHAR_T* AddInNative::GetPropName(long lPropNum, long lPropAlias)
{
	if (lPropNum < 0 || lPropNum >= static_cast<long>(props_.size())) return nullptr;
	const PropDesc& p = props_[lPropNum];
	if (lPropAlias == 0) return AllocString(p.nameEn);
	if (lPropAlias == 1) return AllocString(p.nameRu.empty() ? p.nameEn : p.nameRu);
	return nullptr;
}

bool AddInNative::IsPropReadable(const long lPropNum)
{
	return lPropNum >= 0 && static_cast<size_t>(lPropNum) < props_.size()
	    && bool(props_[lPropNum].getter);
}

bool AddInNative::IsPropWritable(const long lPropNum)
{
	return lPropNum >= 0 && static_cast<size_t>(lPropNum) < props_.size()
	    && bool(props_[lPropNum].setter);
}

bool AddInNative::GetPropVal(const long lPropNum, tVariant* pvarPropVal)
{
	// null-guard на комірку: без нього геттер виконувався б при pvarPropVal == nullptr
	// і повертав true (Set<T> при порожньому pvar тихо виходить). 1С порожню комірку
	// не передає.
	if (!IsPropReadable(lPropNum) || !pvarPropVal) return false;
	PropDesc& p = props_[lPropNum];
	return Guarded([&] { p.getter(VA(pvarPropVal, &p)); return true; });
}

bool AddInNative::SetPropVal(const long lPropNum, tVariant* pvarPropVal)
{
	if (!IsPropWritable(lPropNum) || !pvarPropVal) return false;
	PropDesc& p = props_[lPropNum];
	return Guarded([&] { p.setter(VA(pvarPropVal, &p)); return true; });
}

long AddInNative::GetNMethods()
{
	return static_cast<long>(meths_.size());
}

long AddInNative::FindMethod(const WCHAR_T* wsMethodName)
{
	if (!wsMethodName) return -1;
	const auto it = methIndex_.find(NormalizeName(
		std::u16string(reinterpret_cast<const char16_t*>(wsMethodName))));
	return (it == methIndex_.end()) ? -1 : it->second;
}

const WCHAR_T* AddInNative::GetMethodName(const long lMethodNum, const long lMethodAlias)
{
	if (lMethodNum < 0 || lMethodNum >= static_cast<long>(meths_.size())) return nullptr;
	const MethDesc& m = meths_[lMethodNum];
	if (lMethodAlias == 0) return AllocString(m.nameEn);
	if (lMethodAlias == 1) return AllocString(m.nameRu.empty() ? m.nameEn : m.nameRu);
	return nullptr;
}

long AddInNative::GetNParams(const long lMethodNum)
{
	if (lMethodNum < 0 || static_cast<size_t>(lMethodNum) >= meths_.size()) return 0;
	const MethFunction& handler = meths_[lMethodNum].handler;
	// Альтернативи MethFunction упорядковані за арністю (MethFunctionN на позиції N),
	// тож індекс variant-а і Є кількістю параметрів. Інваріант закріплено static_assert-ами.
	if (handler.valueless_by_exception()) return 0;
	return static_cast<long>(handler.index());
}

// DefaultHelper стоїть у заголовку ПЕРЕД AddInNative (потрібен йому для MethDefaults/
// ParamSpec), тож не міг оголосити параметр типу AddInNative::VariantHelper напряму —
// той вкладений тип іще не існував у точці його власного оголошення. Тут, у .cpp,
// AddInNative вже повністю визначений, а дружба (friend class DefaultHelper в
// AddInNative.h) відкриває доступ до protected VariantHelper.
void DefaultHelper::Apply(tVariant* pvar, AddInNative* addin) const
{
	AddInNative::VariantHelper vh(pvar, addin);
	switch (slot_.index()) {
	case 1: vh = std::get<std::u16string>(slot_); break;
	case 2: vh = std::get<int64_t>(slot_);        break;
	case 3: vh = std::get<double>(slot_);         break;
	case 4: vh = std::get<bool>(slot_);           break;
	default: break;   // Unset (індекс 0) -> нічого не пишемо, комірка вже VTYPE_EMPTY
	}
}

bool AddInNative::GetParamDefValue(const long lMethodNum, const long lParamNum, tVariant* pvarParamDefValue)
{
	if (!pvarParamDefValue) return false;
	return Guarded([&] {
		// Очищення — БЕЗУМОВНО, до перевірки меж методу: викликач передає комірку
		// під "немає дефолту", і вона мусить лишитись валідним VTYPE_EMPTY навіть
		// коли метод/параметр не знайдено, а не чужим сміттям з попереднього виклику.
		VA(pvarParamDefValue).clear();
		if (lMethodNum < 0 || static_cast<size_t>(lMethodNum) >= meths_.size()) return true;
		const MethDesc& m = meths_[lMethodNum];
		const auto it = m.defaults.find(lParamNum);
		if (it == m.defaults.end()) return true;   // немає дефолту -> лишається VTYPE_EMPTY
		it->second.Apply(pvarParamDefValue, this);
		return true;
	});
}

bool AddInNative::HasRetVal(const long lMethodNum)
{
	return lMethodNum >= 0 && static_cast<size_t>(lMethodNum) < meths_.size()
	    && meths_[lMethodNum].hasRetVal;
}

bool AddInNative::CallMethod(MethFunction* func, tVariant* p, MethDesc* m, const long lSizeArray)
{
	// Одна гілка на арність: «якщо у варіанті лежить саме ця арність — перевірити
	// кількість фактичних параметрів і викликати». Перелік гілок породжується з
	// тієї самої межі kMaxArity, що й сам варіант, тож розійтися вони не можуть.
	return TryEachArity(func, p, m, lSizeArray, std::make_index_sequence<kMaxArity + 1>{});
}

// Спільне тіло CallAsProc/CallAsFunc: межі індексу методу, ValidateParams (наш
// механізм ParamSpec, ДО try — як і в чинному коді) і сам виклик у try/catch.
// CallAsFunc НЕ будується поверх CallAsProc — той відв'язує result на вході, і
// композиція «bind -> CallAsProc -> unbind» стерла б прив'язку до комірки
// повернення раніше, ніж Ret() встиг би в неї щось записати.
bool AddInNative::Dispatch(const long n, const tVariant* retValue, tVariant* paParams, const long lSizeArray)
{
	if (n < 0 || static_cast<size_t>(n) >= meths_.size()) return false;
	MethDesc& m = meths_[n];
	CallRecord call(*this, n, retValue, paParams, lSizeArray);
	if (!ValidateParams(m, paParams, lSizeArray)) return false;
	return call.Done(Guarded([&] { return CallMethod(&m.handler, paParams, &m, lSizeArray); }));
}

bool AddInNative::CallAsProc(const long lMethodNum, tVariant* paParams, const long lSizeArray)
{
	// Функцію викликано як процедуру: результат нікуди не писати. Відв'язуємо
	// result ДО диспетчеризації — інакше Ret()-хендлер писав би в комірку від
	// попереднього CallAsFunc (TestRetViaCallAsProc).
	result << VA(nullptr);
	return Dispatch(lMethodNum, nullptr, paParams, lSizeArray);
}

bool AddInNative::CallAsFunc(const long lMethodNum, tVariant* pvarRetValue, tVariant* paParams, const long lSizeArray)
{
	// result вказує на комірку повернення на час диспетчеризації, а після —
	// завжди відв'язується: і за успіху, і за відмови ValidateParams/меж, і за
	// винятку. Інакше хендлер, викликаний згодом як процедура, писав би у
	// звільнену пам'ять caller-а попереднього виклику.
	result << VA(pvarRetValue);
	const bool ok = Dispatch(lMethodNum, pvarRetValue, paParams, lSizeArray);
	result << VA(nullptr);
	return ok;
}

void AddInNative::SetLocale(const WCHAR_T* locale)
{
	// alias перемикає РУ/EN мову кожного тексту помилки нижче й у ValidateParams:
	// локаль, що починається з "rus", означає російську.
	const std::string loc = WCHAR2MB(locale);
	alias = loc.compare(0, 3, "rus") == 0;
}

std::u16string AddInNative::getComponentNames() {
	// Порожній реєстр -> порожній рядок, а не UB: відрізання останнього символу
	// pop_back()-ом на порожньому контейнері читало б з-за меж рядка. Тут роздільник
	// додається ПЕРЕД кожним іменем, крім першого, — трейлінгового символу
	// просто немає, і pop_back() не потрібен.
	std::u16string joined;
	for (const auto& entry : components()) {
		if (!joined.empty()) joined += u'|';
		joined += entry.first;
	}
	return joined;
}

std::u16string AddInNative::AddComponent(const std::u16string& name, CompFunction creator)
{
	components().insert({ name, creator });
	return name;
}

AddInNative* AddInNative::CreateObject(const std::u16string& name) {
	auto it = components().find(name);
	if (it == components().end()) return nullptr;
	AddInNative* object = it->second();
	object->name = name;
	Journal::ObjectCreated(object->journalId_, ServiceTools::SafeWCHAR2MB(name), object->JournalProtocol());
	return object;
}

void AddInNative::AddProperty(const std::u16string& nameEn, const std::u16string& nameRu, const PropFunction& getter, const PropFunction& setter)
{
	const long pos = static_cast<long>(props_.size());
	props_.push_back(PropDesc{ nameEn, nameRu, getter, setter });
	// Дублікат імені -> перше зареєстроване визначає позицію: try_emplace не
	// перезаписує вже наявний ключ. Два імені, що різняться лише регістром,
	// резолвляться на перше зареєстроване (проходу «точний збіг» немає).
	propIndex_.try_emplace(NormalizeName(nameEn), pos);
	if (!nameRu.empty()) propIndex_.try_emplace(NormalizeName(nameRu), pos);
}

void AddInNative::AddProcedure(const std::u16string& nameEn, const std::u16string& nameRu, const MethFunction& handler, const MethDefaults& defs)
{
	RegisterMethod(nameEn, nameRu, handler, defs, {}, /*hasRetVal=*/false);
}

void AddInNative::AddFunction(const std::u16string& nameEn, const std::u16string& nameRu, const MethFunction& handler, const MethDefaults& defs)
{
	RegisterMethod(nameEn, nameRu, handler, defs, {}, /*hasRetVal=*/true);
}

// Спільна точка реєстрації — щоб індекс наповнювався в одному місці.
void AddInNative::RegisterMethod(const std::u16string& nameEn, const std::u16string& nameRu,
                                 const MethFunction& handler, const MethDefaults& defs,
                                 const std::vector<ParamSpec>& params, bool hasRetVal)
{
	const long pos = static_cast<long>(meths_.size());
	meths_.push_back(MethDesc{ nameEn, nameRu, handler, defs, params, hasRetVal });
	// Дублікат імені -> перше зареєстроване визначає позицію: try_emplace не
	// перезаписує вже наявний ключ (див. те саме міркування в AddProperty).
	methIndex_.try_emplace(NormalizeName(nameEn), pos);
	if (!nameRu.empty()) methIndex_.try_emplace(NormalizeName(nameRu), pos);
}

// Будує MethDefaults зі spec-ів: параметри, що мають byDefault, стають дефолтами 1С.
AddInNative::MethDefaults AddInNative::DefaultsFromSpecs(const std::vector<ParamSpec>& params)
{
	MethDefaults defs;
	for (long i = 0; i < (long)params.size(); ++i)
		if (params[i].byDefault) defs.emplace(i, *params[i].byDefault);
	return defs;
}

void AddInNative::AddProcedure(const std::u16string& nameEn, const std::u16string& nameRu,
                               const MethFunction& handler, const std::vector<ParamSpec>& params)
{
	RegisterMethod(nameEn, nameRu, handler, DefaultsFromSpecs(params), params, /*hasRetVal=*/false);
}

void AddInNative::AddFunction(const std::u16string& nameEn, const std::u16string& nameRu,
                              const MethFunction& handler, const std::vector<ParamSpec>& params)
{
	RegisterMethod(nameEn, nameRu, handler, DefaultsFromSpecs(params), params, /*hasRetVal=*/true);
}

bool AddInNative::ValidateParams(MethDesc& m, tVariant* paParams, const long lSizeArray)
{
	for (size_t i = 0; i < m.params.size(); ++i) {
		const ParamSpec& spec = m.params[i];
		if (!spec.required || spec.byDefault) continue;
		const bool missing = (long)i >= lSizeArray
			|| paParams == nullptr
			|| paParams[i].vt == VTYPE_EMPTY;
		if (missing) {
			const std::u16string& pname = alias ? spec.nameRu : spec.nameEn;
			const std::u16string& mname = alias ? m.nameRu : m.nameEn;
			AddError(u"Параметр '" + pname + u"' методу '" + mname +
			         u"' обов'язковий, отримано порожнє значення");
			return false;
		}
	}
	return true;
}

bool ADDIN_API AddInNative::AllocMemory(void** pMemory, unsigned long ulCountByte) const noexcept
{
	return m_iMemory ? m_iMemory->AllocMemory(pMemory, ulCountByte) : false;
}

void ADDIN_API AddInNative::FreeMemory(void** pMemory) const noexcept
{
	if (m_iMemory) m_iMemory->FreeMemory(pMemory);
}

// WinAPI-конвертації замість deprecated std::wstring_convert (проєкт Windows-only).
// Довжину скрізь передаємо явно (src.size()), а не -1: саме це зберігає вбудований
// \0 усередині рядка — з -1 конвертація зупинилась би на першому нулі.
// Навмисна зміна поведінки: на невалідному UTF-8/UTF-16 wstring_convert кидав
// std::range_error; WinAPI з flags=0 підставляє символ-замінник U+FFFD і продовжує.
// Виняток, що вилітає з ServiceTools::SafeMB2WCHAR у виклики логування й у хост 1С,
// гірший за replacement character — тому MB_ERR_INVALID_CHARS/WC_ERR_INVALID_CHARS
// свідомо НЕ використовуємо (вони перетворили б биту послідовність на порожній
// рядок — тиха втрата даних).
std::string AddInNative::WCHAR2MB(std::basic_string_view<WCHAR_T> src)
{
	if (src.empty()) return std::string();
	const wchar_t* wsrc = reinterpret_cast<const wchar_t*>(src.data());
	const int srcLen = static_cast<int>(src.size());
	const int need = ::WideCharToMultiByte(CP_UTF8, 0, wsrc, srcLen, nullptr, 0, nullptr, nullptr);
	if (need <= 0) return std::string();
	std::string out(static_cast<size_t>(need), '\0');
	::WideCharToMultiByte(CP_UTF8, 0, wsrc, srcLen, out.data(), need, nullptr, nullptr);
	return out;
}

// char16_t -> wchar_t на Windows: обидва 2-байтні, тож це поелементна копія,
// а не перекодування.
std::wstring AddInNative::WCHAR2WC(std::basic_string_view<WCHAR_T> src) {
	return std::wstring(src.begin(), src.end());
}

// Прапорці 0 і явна довжина — з тих самих міркувань, що й у WCHAR2MB вище
// (підстановка U+FFFD замість винятка; MB_ERR_INVALID_CHARS не ставимо).
std::u16string AddInNative::MB2WCHAR(std::string_view src) {
	if (src.empty()) return std::u16string();
	const int srcLen = static_cast<int>(src.size());
	const int need = ::MultiByteToWideChar(CP_UTF8, 0, src.data(), srcLen, nullptr, 0);
	if (need <= 0) return std::u16string();
	std::u16string out(static_cast<size_t>(need), u'\0');
	::MultiByteToWideChar(CP_UTF8, 0, src.data(), srcLen, reinterpret_cast<wchar_t*>(out.data()), need);
	return out;
}

std::u16string AddInNative::upper(std::u16string& str)
{
	str = NormalizeName(str);
	return str;
}

std::wstring AddInNative::upper(std::wstring& str)
{
	// wchar_t і char16_t — обидва 2-байтні на Windows: реінтерпретація, не перекодування.
	std::u16string tmp(reinterpret_cast<const char16_t*>(str.data()), str.size());
	tmp = NormalizeName(tmp);
	str.assign(reinterpret_cast<const wchar_t*>(tmp.data()), tmp.size());
	return str;
}

// Прив'язка комірки. Константність методу стосується самого адаптера, не комірки:
// pvar — вказівник-член, тож віддавати його не-const з const-методу коректно.
tVariant* AddInNative::VariantHelper::Bound() const
{
	if (!pvar) throw std::bad_variant_access();
	return pvar;
}

template <typename N>
N AddInNative::VariantHelper::ReadNumeric(TYPEVAR expectedForError) const
{
	tVariant* v = Bound();
	switch (TV_VT(v)) {
	case VTYPE_I2:
	case VTYPE_I4:
	case VTYPE_UI1:
	case VTYPE_ERROR:
		return static_cast<N>(v->lVal);
	case VTYPE_R4:
		return static_cast<N>(TV_R4(v));
	case VTYPE_R8:
		return static_cast<N>(TV_R8(v));
	default:
		throw TypeError(expectedForError);
	}
}

TYPEVAR AddInNative::VariantHelper::type()
{
	return Bound()->vt;
}

uint32_t AddInNative::VariantHelper::size()
{
	if (Bound()->vt != VTYPE_BLOB) throw this->TypeError(VTYPE_BLOB);
	return pvar->strLen;
}

char* AddInNative::VariantHelper::data()
{
	if (Bound()->vt != VTYPE_BLOB) throw this->TypeError(VTYPE_BLOB);
	return pvar->pstrVal;
}

void AddInNative::VariantHelper::clear()
{
	// Рядок і бінарні дані — єдині типи, під які менеджер 1С виділяв пам'ять;
	// решта живе прямо в об'єднанні й звільнення не потребує. Віддати чужий
	// буфер треба ДО tVarInit, бо той затирає вказівник разом з типом.
	const TYPEVAR vt = Bound()->vt;
	const bool ownsBuffer = (vt == VTYPE_PWSTR) || (vt == VTYPE_BLOB);
	if (ownsBuffer) addin->FreeMemory(reinterpret_cast<void**>(&TV_WSTR(pvar)));
	tVarInit(pvar);
}

bool AddInNative::AddError(const std::u16string& descr, long scode)
{
	CallRecord* const call = CallRecord::Of(this);
	if (call && Journal::Enabled(Journal::Level::Error)) {
		try { call->SetError(false, scode, Utf8(descr), false); }
		catch (...) {}
	}
	// Джерело помилки для 1С — префікс "AddIn." + ім'я конкретної компоненти.
	const std::u16string source = u"AddIn." + name;
	const std::u16string text = ServiceTools::WithoutForeignMarks(descr);
	// Синхронізація з Done()/фоновими потоками: читання m_iConnect під тим самим
	// м'ютексом (жоден шлях не викликає AddError, тримаючи connectMutex_).
	std::lock_guard<std::mutex> lock(connectMutex_);
	if (!m_iConnect) return false;
	return m_iConnect->AddError(ADDIN_E_IMPORTANT, (WCHAR_T*)source.c_str(), (WCHAR_T*)text.c_str(), scode);
}

// Людські назви типів для тексту помилки. Пара {EN, RU} на тип — рядки НЕ
// змінюємо (їх бачить 1С-розробник у власному коді). Цілочисельні різновиди
// 1С показує користувачеві однаково — «Целое число»; невідомий тип
// віддає Undefined/Неопределено.
static std::u16string TypeName(TYPEVAR vt, bool alias)
{
	static const std::map<TYPEVAR, std::pair<const char16_t*, const char16_t*>> table = {
		{ VTYPE_EMPTY, { u"Undefined", u"Неопределено"    } },
		{ VTYPE_I2,    { u"Integer",   u"Целое число"     } },
		{ VTYPE_I4,    { u"Integer",   u"Целое число"     } },
		{ VTYPE_UI1,   { u"Integer",   u"Целое число"     } },
		{ VTYPE_ERROR, { u"Integer",   u"Целое число"     } },
		{ VTYPE_R4,    { u"Float",     u"Число"           } },
		{ VTYPE_R8,    { u"Float",     u"Число"           } },
		{ VTYPE_BOOL,  { u"Boolean",   u"Булево"          } },
		{ VTYPE_PSTR,  { u"String",    u"Строка"          } },
		{ VTYPE_PWSTR, { u"String",    u"Строка"          } },
		{ VTYPE_DATE,  { u"Date",      u"Дата"            } },
		{ VTYPE_TM,    { u"Date",      u"Дата"            } },
		{ VTYPE_BLOB,  { u"Binary",    u"Двоичные данные" } },
	};
	const auto it = table.find(vt);
	if (it == table.end()) return alias ? u"Неопределено" : u"Undefined";
	return alias ? it->second.second : it->second.first;
}

std::exception AddInNative::VariantHelper::TypeError(TYPEVAR expected) const
{
	std::basic_stringstream<char16_t, std::char_traits<char16_t>, std::allocator<char16_t>> ss;
	if (addin && addin->alias) {
		ss << u"Ошибка получения значения";
		if (prop) ss << u" при обращении к свойству <" << prop->nameRu << ">";
		if (meth) ss << u" при вызове метода <" << meth->nameRu << ">";
		if (number >= 0) ss << u" параметр <" << number + 1 << ">";
		ss << u" ожидается <" + TypeName(expected, true) << u">";
		if (pvar) ss << u" фактически <" + TypeName(pvar->vt, true) << u">";
	}
	else {
		ss << u"Error getting value";
		if (prop) ss << u" of property <" << prop->nameEn << ">";
		if (meth) ss << u" when calling method <" << meth->nameEn << ">";
		if (number >= 0) ss << u" parameter <" << number + 1 << ">";
		ss << u" expected <" + TypeName(expected, false) << u">";
		if (pvar) ss << u" actual value <" + TypeName(pvar->vt, false) << u">";
	}
	if (addin) addin->AddError(ss.str());
	return std::bad_typeid();
}

// ---- Get<T>(): читання tVariant. Null pvar -> bad_variant_access (протилежно
// до Set<T>, де відʼєднаний result — тихий no-op; див. коментар у Set нижче). ----

template <>
std::u16string AddInNative::VariantHelper::Get<std::u16string>() const
{
	if (Bound()->vt != VTYPE_PWSTR) throw TypeError(VTYPE_PWSTR);
	// Апаратнення: NUL-термінований покажчик, а не (pwstrVal, wstrLen). Порожній
	// pwstrVal (не мало би траплятись за коректного VTYPE_PWSTR) -> визначена
	// поведінка (порожній рядок) замість розіменування нуля.
	if (pvar->pwstrVal == nullptr) return std::u16string();
	return reinterpret_cast<char16_t*>(pvar->pwstrVal);
}

template <>
std::string AddInNative::VariantHelper::Get<std::string>() const
{
	std::u16string str = Get<std::u16string>();
	return WCHAR2MB((WCHAR_T*)str.c_str());
}

template <>
std::wstring AddInNative::VariantHelper::Get<std::wstring>() const
{
	std::u16string str = Get<std::u16string>();
	return WCHAR2WC((WCHAR_T*)str.c_str());
}

template <>
int64_t AddInNative::VariantHelper::Get<int64_t>() const
{
	// Дробову частину відкидає саме приведення в N — так поводилось і чинне ядро.
	return ReadNumeric<int64_t>(VTYPE_I4);
}

template <>
double AddInNative::VariantHelper::Get<double>() const
{
	return ReadNumeric<double>(VTYPE_R4);
}

template <>
bool AddInNative::VariantHelper::Get<bool>() const
{
	// Булеве читання НЕ ділить набір типів із числовим: дійсні сюди не приймаються,
	// бо «0.0 це Ложь?» — питання без однозначної відповіді в термінах 1С.
	const TYPEVAR vt = Bound()->vt;
	if (vt == VTYPE_BOOL) return TV_BOOL(pvar);
	// Цілочисельні різновиди читаються за правилом 1С: нуль — Ложь, решта — Истина.
	const bool isIntegral = (vt == VTYPE_I2) || (vt == VTYPE_I4)
	                     || (vt == VTYPE_UI1) || (vt == VTYPE_ERROR);
	if (isIntegral) return pvar->lVal != 0;
	throw TypeError(VTYPE_BOOL);
}

// ---- Set<T>(): запис у tVariant. Null pvar -> тихий no-op (протилежно до Get<T>).
// CallAsProc навмисно відʼєднує result.pvar, коли функцію викликано як процедуру —
// результат нікуди писати не треба; без цього guard-а clear() кинула б
// bad_variant_access і виклик провалився б попри виконану дію (TestRetViaCallAsProc). ----

template <>
void AddInNative::VariantHelper::Set<std::u16string>(const std::u16string& value)
{
	if (pvar == nullptr) return;
	clear();
	TV_VT(pvar) = VTYPE_PWSTR;
	pvar->pwstrVal = nullptr;
	size_t size = (value.size() + 1) * sizeof(char16_t);
	if (!addin->AllocMemory(reinterpret_cast<void**>(&pvar->pwstrVal), size)) throw std::bad_alloc();
	memcpy(pvar->pwstrVal, value.c_str(), size);
	pvar->wstrLen = value.size();
	while (pvar->wstrLen && pvar->pwstrVal[pvar->wstrLen - 1] == 0) pvar->wstrLen--;
}

template <>
void AddInNative::VariantHelper::Set<std::string>(const std::string& value)
{
	Set<std::u16string>(AddInNative::MB2WCHAR(value));
}

template <>
void AddInNative::VariantHelper::Set<std::wstring>(const std::wstring& value)
{
	// Проєкт Windows-only: sizeof(wchar_t) == 2 гарантовано, тож пряма
	// реінтерпретація в std::u16string, без гілки на WC2MB (видалено разом з ним).
	Set<std::u16string>(std::u16string(reinterpret_cast<const char16_t*>(value.data()), value.size()));
}

template <>
void AddInNative::VariantHelper::Set<int64_t>(const int64_t& value)
{
	// Відʼєднаний result (CallAsProc обнуляє pvar) — тихо відкидаємо присвоєння.
	if (pvar == nullptr) return;
	clear();
	// Що НЕ вміщається в 32 біти, їде дійсним, а не VTYPE_I8: так поводиться чинне
	// ядро, і на це спирається 1С, читаючи великі суми як число.
	const bool fitsInt32 = (value >= INT32_MIN) && (value <= INT32_MAX);
	if (fitsInt32) {
		TV_VT(pvar) = VTYPE_I4;
		TV_I4(pvar) = static_cast<int32_t>(value);
	} else {
		TV_VT(pvar) = VTYPE_R8;
		TV_R8(pvar) = static_cast<double>(value);
	}
}

template <>
void AddInNative::VariantHelper::Set<double>(const double& value)
{
	// Відʼєднаний result (CallAsProc обнуляє pvar) — тихо відкидаємо присвоєння.
	if (pvar == nullptr) return;
	clear();
	TV_VT(pvar) = VTYPE_R8;
	TV_R8(pvar) = value;
}

template <>
void AddInNative::VariantHelper::Set<bool>(const bool& value)
{
	// Відʼєднаний result (CallAsProc обнуляє pvar) — тихо відкидаємо присвоєння.
	if (pvar == nullptr) return;
	clear();
	TV_VT(pvar) = VTYPE_BOOL;
	TV_BOOL(pvar) = value;
}

void AddInNative::VariantHelper::AllocMemory(unsigned long size)
{
	clear();
	if (!addin->AllocMemory((void**)&pvar->pstrVal, size)) throw std::bad_alloc();
	TV_VT(pvar) = VTYPE_BLOB;
	pvar->strLen = size;
}

// ---- Оператори: тонкі обгортки над Set<T>()/Get<T>() (див. коментар у заголовку
// про те, чому вони НЕ inline-визначення в тілі класу). ----

AddInNative::VariantHelper& AddInNative::VariantHelper::operator=(const std::string& str)    { Set(str); return *this; }
AddInNative::VariantHelper& AddInNative::VariantHelper::operator=(const std::wstring& str)   { Set(str); return *this; }
AddInNative::VariantHelper& AddInNative::VariantHelper::operator=(const std::u16string& str) { Set(str); return *this; }
AddInNative::VariantHelper& AddInNative::VariantHelper::operator=(int64_t value)             { Set(value); return *this; }
AddInNative::VariantHelper& AddInNative::VariantHelper::operator=(double value)              { Set(value); return *this; }
AddInNative::VariantHelper& AddInNative::VariantHelper::operator=(bool value)                { Set(value); return *this; }

AddInNative::VariantHelper::operator std::string()    const { return Get<std::string>(); }
AddInNative::VariantHelper::operator std::wstring()   const { return Get<std::wstring>(); }
AddInNative::VariantHelper::operator std::u16string() const { return Get<std::u16string>(); }
AddInNative::VariantHelper::operator int64_t()        const { return Get<int64_t>(); }
AddInNative::VariantHelper::operator double()         const { return Get<double>(); }
AddInNative::VariantHelper::operator bool()           const { return Get<bool>(); }
AddInNative::VariantHelper::operator int()            const { return static_cast<int>(Get<int64_t>()); }

// Копія рядка в пам'яті менеджера 1С — примітив алокації, спільний з W() нижче.
// nullptr, якщо менеджера ще немає або алокація провалилась (на відміну від
// W(), який на цю ж невдачу кидає bad_alloc — контракт W() інакший).
WCHAR_T* AddInNative::AllocString(const std::u16string& src) const
{
	if (!m_iMemory) return nullptr;
	WCHAR_T* dst = nullptr;
	const size_t bytes = (src.size() + 1) * sizeof(WCHAR_T);
	if (!m_iMemory->AllocMemory(reinterpret_cast<void**>(&dst), static_cast<unsigned long>(bytes)))
		return nullptr;
	memcpy(dst, src.c_str(), bytes);
	return dst;
}

WCHAR_T* AddInNative::W(const char16_t* str) const
{
	WCHAR_T* res = AllocString(std::u16string(str));
	if (!res) throw std::bad_alloc();
	return res;
}

