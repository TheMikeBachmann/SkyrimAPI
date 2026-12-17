#pragma once

#include "Forms.h"
#include "Suggest.h"

// Errors thrown by route handlers; Routes.cpp turns them into JSON responses.
namespace api
{
	struct ApiError : std::runtime_error
	{
		ApiError(int a_status, const std::string& a_msg) :
			std::runtime_error(a_msg), status(a_status) {}

		// Machine-readable error code plus "did you mean" candidates, merged
		// into the error body as {"code": ..., "suggestions": [...]}.
		ApiError(int a_status, const std::string& a_msg, std::string a_code, json a_suggestions) :
			std::runtime_error(a_msg), status(a_status)
		{
			extra["code"] = std::move(a_code);
			extra["suggestions"] = a_suggestions.is_array() ? std::move(a_suggestions) : json::array();
		}

		int  status;
		json extra = json::object();
	};

	[[noreturn]] inline void ThrowFormNotFound(const json& a_id, suggest::Want a_want)
	{
		throw ApiError(404, std::format("no form matches {}", a_id.dump()), "form_not_found", suggest::Forms(a_id, a_want));
	}

	// Resolves a form reference that must be a T; throws form_not_found or
	// wrong_form_type (with suggestions) otherwise. a_field names the request
	// field in messages.
	template <class T>
	T* RequireFormAs(const json& a_id, std::string_view a_field, std::string_view a_what, suggest::Want a_want)
	{
		auto form = forms::Resolve(a_id);
		if (!form) {
			ThrowFormNotFound(a_id, a_want);
		}
		auto typed = form->As<T>();
		if (!typed) {
			// Right name, wrong record type: suggest same-named forms that fit.
			json        suggestions = json::array();
			const char* name = form->GetName();
			if (name && *name) {
				suggestions = suggest::Forms(name, a_want);
			}
			throw ApiError(400, std::format("'{}': form {} ({}) is a {}, not {}", a_field, forms::FormIDString(form->GetFormID()), name ? name : "",
									RE::FormTypeToString(form->GetFormType()), a_what),
				"wrong_form_type", std::move(suggestions));
		}
		return typed;
	}
}
